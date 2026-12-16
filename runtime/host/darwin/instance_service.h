#ifndef ELF_RUNTIME_DARWIN_INSTANCE_SERVICE_H
#define ELF_RUNTIME_DARWIN_INSTANCE_SERVICE_H

// An instance's service on a Darwin host (refactor/06-hosts.md, section 6.4): what its workers ask
// on their broker channel (process.h, WORKER_BROKER_FD) because they do not do it themselves: the
// guest's host directories (rootfs.h) and its jobs (instance_jobs.h): the instance's shared records, its terminals and serial ports, the
// handles it holds, the connections it makes through the proxy.
//
// Two transports, one service. On macOS the supervisor (instance.c) serves it in its own process,
// beside the workers it spawns, which the App Sandbox keeps from the host's files. A worker on a
// host that creates no process (host_abilities.h; iOS) runs it in a thread of its own host process
// (instance_service_start), and talks to it on the same channel with the same messages: the worker's
// code is the same either way.

#include "instance_jobs.h"
#include "rootfs.h"
#include "serial.h"

#include <poll.h>
#include <pthread.h>
#include <stddef.h>
#include <sys/types.h>

enum {
    INSTANCE_DIRECT_LIMIT = 256,
    INSTANCE_FS_SHARDS = 8,
    INSTANCE_SHARD_LIMIT = 256,
    INSTANCE_SERVICE_WAITS_MAX = 2 + INSTANCE_DIRECT_LIMIT + KERNEL_DIALS,
};

typedef struct InstanceFsShard {
    const Rootfs *root;
    pthread_mutex_t lock;
    pthread_t thread;
    int started;
    int stop;
    int wake[2];
    int pending[INSTANCE_SHARD_LIMIT];
    size_t pending_count;
} InstanceFsShard;

typedef struct InstanceService {
    Rootfs root;
    InstanceJobs jobs;
    // The broker channel: [0] the service's end, [1] its members' (the workers'), which a supervisor
    // hands each worker it spawns and an in-process worker uses itself.
    int broker[2];
    // Sharded parallel VFS workers for persistent direct channels.
    InstanceFsShard shards[INSTANCE_FS_SHARDS];
    size_t next_shard;
    int gui_host;
    // Fallback persistent direct worker channels.
    int direct[INSTANCE_DIRECT_LIMIT];
    size_t direct_count;
    int64_t last_reap_ns;
    int jobs_reaped;
    // What the dials wait for, from instance_service_waits to instance_service_step.
    KernelDialerWait dials[KERNEL_DIALS];
    size_t dialing;
    // The thread transport (instance_service_start): the thread, and the pipe that stops it.
    pthread_t thread;
    int thread_started;
    int stop[2];
} InstanceService;

// What the service holds: the guest's root and the other host directories `rootfs` names, with
// /tmp in `scratch` (NULL: a private directory the service makes and removes), the serial ports
// `serial` authorized (NULL: none), and the proxy of egress setting `egress` (core/net/egress.h;
// NULL: no proxy, the service dials nothing). 0, or a host errno.
int instance_service_init(InstanceService *service, const RootfsConfig *rootfs, const char *scratch,
                          const HostSerialConfig *serial, const char *egress, int gui_host);
void instance_service_destroy(InstanceService *service);

// One round of the service's waiting loop, for a loop that also waits on more: the descriptors
// it waits on now, into `out` (at most `capacity`, which must hold 1 + KERNEL_DIALS); then, once
// the poll returned, what came, in the same entries.
size_t instance_service_waits(InstanceService *service, struct pollfd *out, size_t capacity);
void instance_service_step(InstanceService *service, const struct pollfd *ready, size_t count);

// The thread transport: host process `member` (this one) is the instance's first member, and a
// thread of it serves the channel from now on, with every host signal blocked. 0, or a host errno.
int instance_service_start(InstanceService *service, pid_t member);
// Same as instance_service_start, reserving `guest_pid` from a snapshot's SNAPSHOT_PROCESS section.
int instance_service_start_restore(InstanceService *service, pid_t member, int32_t guest_pid);
// Stops the thread and waits for it; the service can then be destroyed.
void instance_service_stop(InstanceService *service);

#endif

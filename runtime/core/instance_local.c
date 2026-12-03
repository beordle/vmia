// The instance in memory its processes map (core/instance.h): the process table, the loopback
// network's table, the DNS name table, the channels, the wake-ups and the AF_UNIX sockets over
// the host's memory.

#include "instance.h"
#include "errno_map.h"
#include "net/unix_socket.h"

#include <stddef.h>
#include <string.h>

static KernelLocalInstance *local_of(Instance *instance) { return (KernelLocalInstance *)instance; }

// The loopback table is guarded by its lock word, taken as the process table takes its own.
static int64_t local_loopback(Instance *instance, KernelLoopbackOperation operation, KernelLoopbackName *name,
                              KernelLoopbackName *other) {
    KernelLocalInstance *local = local_of(instance);
    kernel_ptable_lock_word(&local->processes, &local->shared->loopback_lock);
    int64_t result = kernel_loopback_apply(&local->shared->loopback, operation, name, other);
    kernel_ptable_unlock_word(&local->shared->loopback_lock);
    return result;
}

// A broker hold whose file in flight was dropped: the instance's release_handle, as it is when the
// worker set it.
static int release_hold(void *context, int64_t hold) {
    Instance *instance = context;
    return instance->release_handle ? instance->release_handle(instance, hold) : -LINUX_EOPNOTSUPP;
}

// The DNS name table likewise, under a lock word of its own.
static int64_t local_dns_map(const KernelDnsMapAccess *access, KernelDnsMapOperation operation,
                             KernelDnsMapping *mapping) {
    KernelLocalInstance *local = (KernelLocalInstance *)((char *)access - offsetof(KernelLocalInstance, dns_map));
    kernel_ptable_lock_word(&local->processes, &local->shared->dns_lock);
    int64_t result = kernel_dns_map_apply(&local->shared->dns, operation, mapping);
    kernel_ptable_unlock_word(&local->shared->dns_lock);
    return result;
}

int kernel_local_instance_init(KernelLocalInstance *local, KernelInstanceShared *shared, int format,
                               const KernelProcessTableHost *host, const KernelWakeHost *wake, void *context) {
    if (format) {
        kernel_ptable_format(&shared->processes);
        atomic_store(&shared->loopback_lock, 0);
        kernel_loopback_init(&shared->loopback);
        atomic_store(&shared->dns_lock, 0);
        kernel_dns_map_init(&shared->dns);
        kernel_channel_format(&shared->channels);
        kernel_mount_space_format(&shared->mounts);
        memset(&shared->fuse, 0, sizeof(shared->fuse));
        memset(&shared->wake, 0, sizeof(shared->wake));
        kernel_unix_format(&shared->unix_sockets);
    } else if (kernel_ptable_check(&shared->processes) || kernel_channel_check(&shared->channels) ||
               kernel_unix_check(&shared->unix_sockets)) {
        return -LINUX_EINVAL;
    }
    *local = (KernelLocalInstance){
        .instance = {.processes = &local->processes, .loopback = local_loopback, .dns_map = &local->dns_map,
                     .channels = &local->channels, .mounts = &shared->mounts, .fuse = &shared->fuse,
                     .unix_sockets = &local->unix_sockets, .wake = &local->wake},
        .shared = shared,
        .dns_map = {.apply = local_dns_map}};
    kernel_ptable_attach(&local->processes, &shared->processes, host, context);
    kernel_channels_attach(&local->channels, &shared->channels, &shared->payloads, &local->processes);
    kernel_wake_init(&local->wake, &shared->wake, &local->processes, wake, context);
    kernel_unix_attach(&local->unix_sockets, &shared->unix_sockets, &shared->unix_data, &local->processes, &local->wake);
    local->unix_sockets.release_hold = release_hold;
    local->unix_sockets.context = &local->instance;
    return 0;
}

void kernel_local_instance_destroy(KernelLocalInstance *local) { kernel_wake_destroy(&local->wake); }

void kernel_local_instance_forked(KernelLocalInstance *local) {
    kernel_wake_forked(&local->wake);
    kernel_unix_forked(&local->unix_sockets);
}

void kernel_instance_process_gone(Instance *instance, int64_t host, int status, uint64_t user_ns,
                                  uint64_t system_ns) {
    if (!instance || !instance->processes) return;
    int32_t pid = kernel_ptable_host_exited(instance->processes, host, status, user_ns, system_ns);
    if (pid <= 0) return;
    if (instance->channels) kernel_channel_process_gone(instance->channels, pid, host);
    kernel_fuse_process_gone(instance, pid);
    if (instance->unix_sockets) kernel_unix_process_gone(instance->unix_sockets, pid);
    if (instance->wake) kernel_wake_process_gone(instance->wake->area, pid);
}

int kernel_instance_process_host(Instance *instance, int32_t pid, int64_t *host) {
    KernelPidRecord record;
    if (!instance->processes || kernel_ptable_get(instance->processes, pid, &record) ||
        record.kind != KERNEL_PID_PROCESS || record.state == KERNEL_PID_ZOMBIE || !record.host ||
        (record.flags & KERNEL_PID_HOST_GONE))
        return -LINUX_ESRCH;
    *host = record.host;
    return 0;
}

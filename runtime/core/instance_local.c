// The instance in memory its processes map (core/instance.h): the process table, the loopback
// network's table and the DNS name table over the host's memory, and a table of Unix domain socket
// names behind a lock of this process.

#include "instance.h"
#include "errno_map.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

struct KernelLocalName {
    KernelLocalName *next;
    uintptr_t socket;
    char name[];
};

static KernelLocalInstance *local_of(Instance *instance) { return (KernelLocalInstance *)instance; }

static KernelLocalName **find_name(KernelLocalInstance *local, const char *name) {
    KernelLocalName **entry = &local->names;
    while (*entry && strcmp((*entry)->name, name)) entry = &(*entry)->next;
    return entry;
}

static int64_t local_bind(Instance *instance, KernelLocalOperation operation, const char *name, uintptr_t *socket) {
    if (!name || !*name) return -LINUX_EINVAL;
    KernelLocalInstance *local = local_of(instance);
    int64_t result = 0;
    kernel_mutex_lock(&local->lock);
    KernelLocalName **entry = find_name(local, name);
    switch (operation) {
    case KERNEL_LOCAL_BIND: {
        size_t length = strlen(name) + 1;
        KernelLocalName *bound = *entry ? NULL : malloc(sizeof(*bound) + length);
        if (*entry) result = -LINUX_EADDRINUSE;
        else if (!bound) result = -LINUX_ENOMEM;
        else {
            bound->next = NULL;
            bound->socket = *socket;
            memcpy(bound->name, name, length);
            *entry = bound;
        }
        break;
    }
    case KERNEL_LOCAL_CONNECT:
        if (*entry) *socket = (*entry)->socket;
        else result = -LINUX_ECONNREFUSED;
        break;
    case KERNEL_LOCAL_UNBIND:
        if (*entry && (*entry)->socket == *socket) {
            KernelLocalName *gone = *entry;
            *entry = gone->next;
            free(gone);
        }
        break;
    default:
        result = -LINUX_EINVAL;
    }
    kernel_mutex_unlock(&local->lock);
    return result;
}

// The loopback table is guarded by its lock word, taken as the process table takes its own.
static int64_t local_loopback(Instance *instance, KernelLoopbackOperation operation, KernelLoopbackName *name,
                              KernelLoopbackName *other) {
    KernelLocalInstance *local = local_of(instance);
    kernel_ptable_lock_word(&local->processes, &local->shared->loopback_lock);
    int64_t result = kernel_loopback_apply(&local->shared->loopback, operation, name, other);
    kernel_ptable_unlock_word(&local->shared->loopback_lock);
    return result;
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
                               const KernelProcessTableHost *host, void *context) {
    if (format) {
        kernel_ptable_format(&shared->processes);
        atomic_store(&shared->loopback_lock, 0);
        kernel_loopback_init(&shared->loopback);
        atomic_store(&shared->dns_lock, 0);
        kernel_dns_map_init(&shared->dns);
        kernel_channel_format(&shared->channels);
        kernel_mount_space_format(&shared->mounts);
        memset(&shared->fuse, 0, sizeof(shared->fuse));
        kernel_lease_format(&shared->leases);
    } else if (kernel_ptable_check(&shared->processes) || kernel_channel_check(&shared->channels)) {
        return -LINUX_EINVAL;
    }
    *local = (KernelLocalInstance){
        .instance = {.processes = &local->processes, .local_bind = local_bind, .loopback = local_loopback,
                     .dns_map = &local->dns_map, .channels = &local->channels, .mounts = &shared->mounts,
                     .fuse = &shared->fuse, .leases = &shared->leases},
        .shared = shared,
        .dns_map = {.apply = local_dns_map}};
    kernel_ptable_attach(&local->processes, &shared->processes, host, context);
    kernel_channels_attach(&local->channels, &shared->channels, &shared->payloads, &local->processes);
    kernel_mutex_init(&local->lock);
    return 0;
}

void kernel_local_instance_destroy(KernelLocalInstance *local) {
    while (local->names) {
        KernelLocalName *name = local->names;
        local->names = name->next;
        free(name);
    }
    kernel_mutex_destroy(&local->lock);
}

void kernel_instance_process_gone(Instance *instance, int64_t host, int status, uint64_t user_ns,
                                  uint64_t system_ns) {
    if (!instance || !instance->processes) return;
    int32_t pid = kernel_ptable_host_exited(instance->processes, host, status, user_ns, system_ns);
    if (pid <= 0) return;
    if (instance->channels) kernel_channel_process_gone(instance->channels, pid, host);
    kernel_lease_process_gone(instance->leases, instance->processes, pid);
    kernel_fuse_process_gone(instance, pid);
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

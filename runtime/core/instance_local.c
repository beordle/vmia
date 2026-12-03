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
        memset(&shared->keepers, 0, sizeof(shared->keepers));
    } else if (kernel_ptable_check(&shared->processes) || kernel_channel_check(&shared->channels)) {
        return -LINUX_EINVAL;
    }
    *local = (KernelLocalInstance){
        .instance = {.processes = &local->processes, .local_bind = local_bind, .loopback = local_loopback,
                     .dns_map = &local->dns_map, .channels = &local->channels, .mounts = &shared->mounts,
                     .fuse = &shared->fuse, .keepers = &shared->keepers},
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

// ---- Keepers (core/instance.h) ------------------------------------------------------------------
//
// Lock-free: a keeper runs once the process it keeps is gone, and that process may have died
// holding any lock. Each entry belongs to one member host process, which fills it as it starts;
// its keeper and its reaper then only change the keeper word; the death's report frees it.

enum { KEEPER_CHECKS = 256 }; // yields between two looks at whether a keeper is still there

static KernelKeeper *keeper_entry(KernelKeepers *keepers, int64_t host) {
    if (!keepers || host <= 0) return NULL;
    for (unsigned index = 0; index < KERNEL_PID_SLOTS; ++index)
        if (atomic_load(&keepers->entries[index].host) == host) return &keepers->entries[index];
    return NULL;
}

int kernel_instance_keep(Instance *instance, int64_t host, int64_t keeper) {
    KernelKeepers *keepers = instance ? instance->keepers : NULL;
    if (!keepers || host <= 0 || keeper <= 0) return -LINUX_EINVAL;
    // One left by a process whose host id this one has now, which nobody reported, is this one's.
    KernelKeeper *entry = keeper_entry(keepers, host);
    for (unsigned index = 0; !entry && index < KERNEL_PID_SLOTS; ++index) {
        int64_t free = 0;
        if (atomic_compare_exchange_strong(&keepers->entries[index].host, &free, host)) entry = &keepers->entries[index];
    }
    if (!entry) return -LINUX_ENOSPC;
    atomic_store(&entry->keeper, keeper);
    return 0;
}

int kernel_instance_keeping(Instance *instance, int64_t host, int64_t keeper) {
    KernelKeeper *entry = keeper_entry(instance ? instance->keepers : NULL, host);
    return entry && atomic_compare_exchange_strong(&entry->keeper, &keeper, -keeper);
}

void kernel_instance_kept(Instance *instance, int64_t host, int64_t keeper) {
    KernelKeeper *entry = keeper_entry(instance ? instance->keepers : NULL, host);
    int64_t walking = -keeper;
    if (entry && !atomic_compare_exchange_strong(&entry->keeper, &walking, 0))
        atomic_compare_exchange_strong(&entry->keeper, &keeper, 0);
}

void kernel_instance_process_ending(Instance *instance, int64_t host) {
    KernelProcessTable *table = instance ? instance->processes : NULL;
    KernelKeeper *entry = table ? keeper_entry(instance->keepers, host) : NULL;
    const KernelProcessTableHost *ops = table ? table->host : NULL;
    for (unsigned spins = 1; entry; ++spins) {
        // The lists first: a keeper that has not started yet (a positive word) and finds none
        // takes nothing, since it marks the word before it takes any.
        int lists = kernel_ptable_host_has_robust_lists(table, host);
        int64_t keeper = atomic_load(&entry->keeper);
        if (!keeper || atomic_load(&entry->host) != host || (keeper > 0 && !lists)) return;
        if (ops && ops->alive && !(spins % KEEPER_CHECKS) && !ops->alive(table->context, keeper < 0 ? -keeper : keeper))
            return;
        if (ops && ops->yield) ops->yield();
    }
}

// The report of host process `host`'s death frees its entry, and empties those it kept.
static void keepers_process_gone(KernelKeepers *keepers, int64_t host) {
    if (!keepers || host <= 0) return;
    for (unsigned index = 0; index < KERNEL_PID_SLOTS; ++index) {
        KernelKeeper *entry = &keepers->entries[index];
        int64_t kept = host, walking = -host;
        if (!atomic_compare_exchange_strong(&entry->keeper, &kept, 0)) atomic_compare_exchange_strong(&entry->keeper, &walking, 0);
        int64_t own = host;
        if (atomic_load(&entry->host) == host) {
            atomic_store(&entry->keeper, 0);
            atomic_compare_exchange_strong(&entry->host, &own, 0);
        }
    }
}

void kernel_instance_process_gone(Instance *instance, int64_t host, int status, uint64_t user_ns,
                                  uint64_t system_ns) {
    if (!instance || !instance->processes) return;
    keepers_process_gone(instance->keepers, host);
    int32_t pid = kernel_ptable_host_exited(instance->processes, host, status, user_ns, system_ns);
    if (pid <= 0) return;
    if (instance->channels) kernel_channel_process_gone(instance->channels, pid, host);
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

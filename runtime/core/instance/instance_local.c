// The instance in memory its processes map (core/instance/instance.h): the process table, the loopback
// network's table, the DNS name table, the channels, the wake-ups and the AF_UNIX sockets over
// the host's memory.

#include "instance.h"
#include "../dcache.h"
#include "../errno_map.h"
#include "../net/unix_socket.h"

#include <stddef.h>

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

// A file in flight that was dropped: a broker hold goes through the instance's release_handle, as
// it is when the worker set it; an open file description's pin goes.
static int release_hold(void *context, const KernelUnixRight *right) {
    Instance *instance = context;
    if (right->kind == KERNEL_UNIX_RIGHT_DESCRIPTION)
        return instance->objects ? kernel_object_pin(instance->objects, right->description, -1) : 0;
    return instance->release_handle ? instance->release_handle(instance, right->hold) : -LINUX_EOPNOTSUPP;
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
        // Zeroed is empty (instance.h): only the headers and counters that are not zero.
        kernel_ptable_format(&shared->processes);
        kernel_loopback_init(&shared->loopback);
        kernel_dns_map_init(&shared->dns);
        kernel_channel_format(&shared->channels);
        kernel_mount_space_format(&shared->mounts);
        kernel_unix_format(&shared->unix_sockets);
        kernel_lease_format(&shared->leases);
        kernel_tmpfs_store_format(&shared->tmpfs);
        guest_host_cpu_probe(&shared->host_cpu);
        kernel_object_table_format(&shared->objects);
        memset(&shared->futexes, 0, sizeof(shared->futexes));
    } else if (kernel_ptable_check(&shared->processes) || kernel_channel_check(&shared->channels) ||
               kernel_unix_check(&shared->unix_sockets) || kernel_tmpfs_store_check(&shared->tmpfs)) {
        return -LINUX_EINVAL;
    }
    guest_host_cpu_adopt(&shared->host_cpu);
    *local = (KernelLocalInstance){
        .instance = {.processes = &local->processes, .loopback = local_loopback, .dns_map = &local->dns_map,
                     .channels = &local->channels, .mounts = &shared->mounts, .fuse = &shared->fuse,
                     .unix_sockets = &local->unix_sockets, .wake = &local->wake, .keepers = &shared->keepers,
                     .leases = &shared->leases, .dcache = &shared->dcache,
                     .tmpfs = &shared->tmpfs, .objects = &local->objects, .futexes = &local->futexes,
                     .descriptions = &local->descriptions},
        .shared = shared,
        .dns_map = {.apply = local_dns_map}};
    kernel_ptable_attach(&local->processes, &shared->processes, host, context);
    kernel_channels_attach(&local->channels, &shared->channels, &shared->payloads, &local->processes);
    kernel_wake_init(&local->wake, &shared->wake, &local->processes, wake, context);
    kernel_unix_attach(&local->unix_sockets, &shared->unix_sockets, &shared->unix_data, &local->processes, &local->wake);
    local->unix_sockets.release_hold = release_hold;
    local->unix_sockets.context = &local->instance;
    kernel_objects_attach(&local->objects, &shared->objects, &local->processes);
    kernel_descriptions_attach(&local->descriptions, &shared->descriptions, &local->objects);
    kernel_futex_shared_attach(&local->futexes, &shared->futexes, &local->processes, &local->wake);
    return 0;
}

void kernel_local_instance_destroy(KernelLocalInstance *local) { kernel_wake_destroy(&local->wake); }

void kernel_local_instance_forked(KernelLocalInstance *local) {
    kernel_wake_forked(&local->wake);
    kernel_unix_forked(&local->unix_sockets);
    kernel_descriptions_forked(&local->descriptions);
    kernel_dcache_forked();
}

// ---- Keepers (core/instance/instance.h) ------------------------------------------------------------------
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
    kernel_lease_process_gone(instance->leases, instance->processes, pid);
    kernel_fuse_process_gone(instance, pid);
    if (instance->unix_sockets) kernel_unix_process_gone(instance->unix_sockets, pid);
    kernel_futex_shared_process_gone(instance->futexes, pid);
    kernel_objects_process_gone(instance->objects, pid);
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

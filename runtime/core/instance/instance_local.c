// The instance in memory its processes map (core/instance/instance.h): the process table, the loopback
// network's table, the DNS name table, the channels, the wake-ups and the AF_UNIX sockets over
// the host's memory.

#include "core/instance/instance.h"
#include "core/fs/dcache.h"
#include "core/linux_errno.h"
#include "core/net/unix_socket.h"

#include <stdalign.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static KernelLocalInstance *local_of(Instance *instance) { return (KernelLocalInstance *)instance; }

static void channel_space_changed(void *context, int aborted) {
    KernelLocalInstance *local = context;
    kernel_wake_notify(&local->wake, &local->shared->events.channel_space, GUEST_EVENT_OUT);
    kernel_wake_notify(&local->wake, &local->shared->events.channel_writable, GUEST_EVENT_IN);
    // A normal dequeue cannot turn a send right into a dead name.
    if (aborted) kernel_wake_notify(&local->wake, &local->shared->events.channel_notify, GUEST_EVENT_IN);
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

// A broker hold whose file in flight was dropped: the instance's release_handle, as it is when the
// worker set it.
static int release_hold(void *context, int64_t hold) {
    Instance *instance = context;
    return instance->release_handle ? instance->release_handle(instance, hold) : -LINUX_EOPNOTSUPP;
}

// Run cleanup after releasing the Unix queue lock. Tmpfs reaps inode and name
// references on its next lookup or file operation under the store lock.
static void reap_unix_descriptions(void *context, unsigned retired_rights) {
    Instance *instance = context;
    if (retired_rights & (1u << KERNEL_FILE_RIGHT_SOCKET)) {
        if (instance->reap_sockets) instance->reap_sockets(instance);
        kernel_udp_reap(instance);
        // A TCP socket's endpoint is its description's: a description a dropped message carried
        // ended without a close.
        if (instance->unix_sockets) kernel_transport_sweep_owners(instance->unix_sockets);
    }
    if (retired_rights & (1u << KERNEL_FILE_RIGHT_FIFO)) kernel_shared_fifo_reap(instance);
    if (retired_rights & ((1u << KERNEL_FILE_RIGHT_SOCKET) | (1u << KERNEL_FILE_RIGHT_EVENT) |
                          (1u << KERNEL_FILE_RIGHT_FIFO) | (1u << KERNEL_FILE_RIGHT_HANDLE)))
        kernel_shared_epoll_reap(instance);
    if (retired_rights & ((1u << KERNEL_FILE_RIGHT_TMPFS) | (1u << KERNEL_FILE_RIGHT_FIFO) |
                          (1u << KERNEL_FILE_RIGHT_ENDPOINT)))
        kernel_instance_file_locks_reap(instance, 0);
}

// A unix endpoint's change, for the shared epolls that watch it (KernelUnix.epoll_changed).
static void unix_epoll_changed(void *context, uint32_t endpoint, uint32_t events) {
    kernel_shared_epoll_unix_changed(context, endpoint, events);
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

// The answer cache likewise.
static int64_t local_dns_cache(const KernelDnsCacheAccess *access, KernelDnsCacheOperation operation,
                               KernelDnsCacheRequest *request) {
    KernelLocalInstance *local = (KernelLocalInstance *)((char *)access - offsetof(KernelLocalInstance, dns_cache));
    kernel_ptable_lock_word(&local->processes, &local->shared->dns_cache_lock);
    int64_t result = kernel_dns_cache_apply(&local->shared->dns_cache, operation, request);
    kernel_ptable_unlock_word(&local->shared->dns_cache_lock);
    return result;
}

// KernelProcessTable.ring: through the instance's doorbells (core/event/wake.h).
static void ring_host(KernelProcessTable *table, int64_t host) { kernel_wake_ring_host(table->ring_context, host); }
static void rehost(KernelProcessTable *table, int32_t pid, int64_t host) {
    kernel_wake_rehost(table->ring_context, pid, host);
}

int kernel_local_instance_init(KernelLocalInstance *local, KernelInstanceShared *shared, int format,
                               const KernelProcessTableHost *host, const KernelWakeHost *wake, void *context) {
    if (format) {
        // Zeroed is empty (instance.h): only the headers and counters that are not zero.
        kernel_ptable_format(&shared->processes);
        kernel_loopback_init(&shared->loopback);
        kernel_dns_map_init(&shared->dns);
        kernel_channel_format(&shared->channels);
        kernel_mount_space_format(shared->mounts);
        kernel_unix_format(&shared->unix_sockets);
        for (unsigned i = 0; i < 2; ++i) {
            shared->netlink.uplink_neigh[i].retrans_ms = 1000;
            shared->netlink.uplink_neigh[i].ucast_solicit = 3;
        }
        kernel_lease_format(&shared->leases);
        kernel_tmpfs_store_format(&shared->tmpfs);
        guest_host_cpu_probe(&shared->host_cpu);
        kernel_object_table_format(&shared->objects);
        kernel_sysv_format(&shared->sysv);
        memset(&shared->futexes, 0, sizeof(shared->futexes));
    } else if (kernel_ptable_check(&shared->processes) || kernel_channel_check(&shared->channels) ||
               kernel_unix_check(&shared->unix_sockets) || kernel_tmpfs_store_check(&shared->tmpfs) ||
               kernel_sysv_check(&shared->sysv)) {
        return -LINUX_EINVAL;
    }
    guest_host_cpu_adopt(&shared->host_cpu);
    // A process that joins a restored instance by itself (not a fork, whose offset is its
    // parent's) reads the instance's monotonic clock, not the host's (core/task/clock.h).
    if (!format) kernel_clock_join(&shared->clock);
    kernel_clock_attach(&shared->clock.wall); // the instance's wall clock, which its guests may set
    // Not `*local = (KernelLocalInstance){...}`: that writes the whole of it, the table of this
    // process's views of shared descriptions too (KERNEL_OBJECTS pointers, half a megabyte, which
    // the compiler may build on the stack first), whose pages are touched only as descriptions are
    // used. The caller gives it zeroed (instance.h).
    memset(local, 0, offsetof(KernelLocalInstance, description_entries));
    local->instance = (Instance){.processes = &local->processes, .loopback = local_loopback, .dns_map = &local->dns_map,
                     .dns_cache = &local->dns_cache, .dns_settled = &shared->dns_settled,
                     .channels = &local->channels, .mounts = shared->mounts, .binfmt = &shared->binfmt, .cgroups = &shared->cgroups,
                     .fuse = &shared->fuse,
                     .fuse_devices = &local->fuse_devices,
                     .unix_sockets = &local->unix_sockets, .wake = &local->wake,
                     .task_exits = &shared->task_exits, .keepers = &shared->keepers,
                     .leases = &shared->leases, .dcache = &shared->dcache,
                     .tmpfs = &shared->tmpfs, .tmpfs_rights_views = local->tmpfs_rights_views,
                     .sysv = &shared->sysv,
                     .objects = &local->objects, .images = &shared->images, .futexes = &local->futexes,
                     .description_files = &local->description_files,
                     .file_locks = &shared->file_locks, .events = &shared->events, .host_ready = &local->host_ready,
                     .fifos = &shared->fifos, .ptys = &shared->ptys,
                     .snapshot_coord = &shared->snapshot_coord, .fifo_inodes = &kernel_tmpfs_fifo_inodes,
                     .pipe_payloads = &shared->pipe_payloads, .inet_sockets = &shared->inet_sockets,
                     .camera = &shared->camera, .screen = &shared->screen, .binder = &shared->binder, .power = &shared->power,
                     .pressure_attr = &shared->pressure_attr, .proc_options = &shared->proc_options, .mmap_rnd_bits = &shared->mmap_rnd_bits,
                     .mmap_rnd_compat_bits = &shared->mmap_rnd_compat_bits,
                     .clock = &shared->clock,
                     .uevents = &shared->uevents,
                     .kmsg = &shared->kmsg,
                     .trace = &shared->trace,
                     .darwin_scanout = &shared->darwin_scanout, .darwin_pointer = &shared->darwin_pointer,
                     .darwin_keyboard = &shared->darwin_keyboard,
                     .darwin_display_mode = &shared->darwin_display_mode,
                     .darwin_clipboard = &shared->darwin_clipboard,
                     .darwin_lsd = &shared->darwin_lsd,
                     .darwin_host_ports = &shared->darwin_host_ports,
                     .darwin_devices = &shared->darwin_devices,
                     .darwin_fileports = &shared->darwin_fileports,
                     .netlink = &shared->netlink};
    local->shared = shared;
    local->dns_map = (KernelDnsMapAccess){.apply = local_dns_map};
    local->dns_cache = (KernelDnsCacheAccess){.apply = local_dns_cache};
    kernel_ptable_attach(&local->processes, &shared->processes, host, context);
    kernel_ptable_darwin_attach(&local->processes);
    kernel_cred_group_lists_attach(&shared->processes.group_lists);
    kernel_channels_attach(&local->channels, &shared->channels, &shared->payloads, &local->processes);
    kernel_mutex_init(&local->fuse_devices.lock);
    kernel_wake_init(&local->wake, &shared->wake, &local->processes, wake, context);
    local->channels.space_changed = channel_space_changed;
    local->channels.space_context = local;
    local->processes.ring = ring_host;
    local->processes.rehost = rehost;
    local->processes.ring_context = &local->wake;
    local->processes.transfers = &shared->transfers;
    kernel_host_ready_init(&local->host_ready, &local->instance);
    kernel_unix_attach(&local->unix_sockets, &shared->unix_sockets, &shared->unix_data, &local->processes, &local->wake);
    local->unix_sockets.epoll_wake = &shared->events.changed;
    local->unix_sockets.epoll_changed = unix_epoll_changed;
    local->unix_sockets.release_hold = release_hold;
    local->unix_sockets.objects = &local->objects;
    local->unix_sockets.reap_descriptions = reap_unix_descriptions;
    local->unix_sockets.context = &local->instance;
    kernel_objects_attach(&local->objects, &shared->objects, &local->processes);
    local->channels.objects = &local->objects;
    guest_description_files_init(&local->description_files, local->description_entries, KERNEL_OBJECTS);
    kernel_futex_shared_attach(&local->futexes, &shared->futexes, &local->processes, &local->wake);
    // Attaching writes nothing to the shared records: until the first perf_event_open, its pages
    // stay untouched but the gate's (core/perf/perf.h).
    kernel_perf_attach(&local->perf, &shared->perf_gate, &shared->perf, &kernel_perf_instance_host, &local->instance,
                       &local->processes, &local->wake);
    local->instance.perf = &local->perf;
    return 0;
}

// Aligned by hand, since not every host's C library has aligned_alloc (Windows' has not): the block
// malloc gives holds the instance at the first aligned address after a pointer's room, and that
// pointer, just before the instance, is the block to free.
KernelLocalInstance *kernel_local_instance_alloc(void) {
    size_t align = alignof(KernelLocalInstance);
    unsigned char *block = malloc(sizeof(KernelLocalInstance) + sizeof(void *) + align - 1);
    if (!block) return NULL;
    uintptr_t at = ((uintptr_t)(block + sizeof(void *)) + align - 1) & ~(uintptr_t)(align - 1);
    KernelLocalInstance *local = (KernelLocalInstance *)at;
    memcpy((unsigned char *)local - sizeof(void *), &block, sizeof(block));
    memset(local, 0, sizeof(*local));
    return local;
}

void kernel_local_instance_free(KernelLocalInstance *local) {
    if (!local) return;
    void *block;
    memcpy(&block, (unsigned char *)local - sizeof(void *), sizeof(block));
    free(block);
}

void kernel_local_instance_destroy(KernelLocalInstance *local) {
    if (local->shared && kernel_clock_wall() == &local->shared->clock.wall) kernel_clock_attach(NULL);
    kernel_tmpfs_rights_destroy(&local->instance);
    kernel_perf_detach(&local->perf);
    kernel_wake_destroy(&local->wake);
    kernel_mutex_destroy(&local->host_ready.lock);
    kernel_mutex_destroy(&local->fuse_devices.lock);
    guest_description_files_destroy(&local->description_files);
    // Zeroed, as kernel_local_instance_init takes it again.
    memset(local, 0, sizeof(*local));
}

void kernel_local_instance_forked(KernelLocalInstance *local) {
    // A fork of a process that has the instance's clock has it already; a fork of one that may
    // not (Linux's zygote, which was forked before a restore set the clock: its workers run
    // `vmia exec`'s processes and execve's new programs) takes it (core/task/clock.h).
    if (local->shared) kernel_clock_join(&local->shared->clock);
    kernel_wake_forked(&local->wake);
    kernel_perf_forked(&local->perf);
    kernel_host_ready_forked(&local->host_ready);
    kernel_unix_forked(&local->unix_sockets);
    guest_description_files_forked(&local->description_files);
    kernel_dcache_forked();
}

// ---- Keepers (core/instance/instance.h) ------------------------------------------------------------------
//
// Lock-free: a keeper runs once the process it keeps is gone, and that process may have died
// holding any lock. Each entry belongs to one member host process, which fills it as it starts;
// its keeper and its reaper then only change the keeper word; the death's report frees it.

enum { KEEPER_CHECKS = 256 }; // yields between two looks at whether a keeper is still there

static KernelKeeper *keeper_entry(KernelKeepers *keepers, int64_t host) {
    if (!keepers || host <= 0 || !atomic_load_explicit(&keepers->active, memory_order_acquire)) return NULL;
    uint32_t limit = atomic_load_explicit(&keepers->high_water, memory_order_acquire);
    if (limit > KERNEL_PID_SLOTS) limit = KERNEL_PID_SLOTS;
    for (uint32_t index = 0; index < limit; ++index)
        if (atomic_load_explicit(&keepers->entries[index].host, memory_order_relaxed) == host)
            return &keepers->entries[index];
    return NULL;
}

int kernel_instance_keep(Instance *instance, int64_t host, int64_t keeper) {
    KernelKeepers *keepers = instance ? instance->keepers : NULL;
    if (!keepers || host <= 0 || keeper <= 0) return -LINUX_EINVAL;
    // One left by a process whose host id this one has now, which nobody reported, is this one's.
    KernelKeeper *entry = keeper_entry(keepers, host);
    if (!entry) {
        atomic_fetch_add_explicit(&keepers->active, 1u, memory_order_acq_rel);
        for (uint32_t index = 0; !entry && index < KERNEL_PID_SLOTS; ++index) {
            int64_t free = 0;
            if (atomic_load_explicit(&keepers->entries[index].host, memory_order_relaxed) == 0 &&
                atomic_compare_exchange_strong(&keepers->entries[index].host, &free, host)) {
                entry = &keepers->entries[index];
                uint32_t hw = atomic_load_explicit(&keepers->high_water, memory_order_relaxed);
                while (index + 1 > hw &&
                       !atomic_compare_exchange_weak_explicit(&keepers->high_water, &hw, index + 1,
                                                              memory_order_release, memory_order_relaxed)) {}
            }
        }
        if (!entry) {
            atomic_fetch_sub_explicit(&keepers->active, 1u, memory_order_relaxed);
            return -LINUX_ENOSPC;
        }
    }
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
    if (!keepers || host <= 0 || !atomic_load_explicit(&keepers->active, memory_order_acquire)) return;
    uint32_t limit = atomic_load_explicit(&keepers->high_water, memory_order_acquire);
    if (limit > KERNEL_PID_SLOTS) limit = KERNEL_PID_SLOTS;
    for (uint32_t index = 0; index < limit; ++index) {
        KernelKeeper *entry = &keepers->entries[index];
        int64_t k = atomic_load_explicit(&entry->keeper, memory_order_relaxed);
        if (k == host) {
            int64_t kept = host;
            if (!atomic_compare_exchange_strong(&entry->keeper, &kept, 0) && kept == -host)
                atomic_compare_exchange_strong(&entry->keeper, &kept, 0);
        } else if (k == -host) {
            int64_t walking = -host;
            atomic_compare_exchange_strong(&entry->keeper, &walking, 0);
        }
        if (atomic_load_explicit(&entry->host, memory_order_relaxed) == host) {
            int64_t own = host;
            atomic_store(&entry->keeper, 0);
            if (atomic_compare_exchange_strong(&entry->host, &own, 0))
                atomic_fetch_sub_explicit(&keepers->active, 1u, memory_order_release);
        }
    }
}

// What a dead process lets go of, as Linux's do_exit does before exit_notify: its file locks (its
// SEM_UNDO adjustments applied), what the instance's channels and their users hold for it, its
// AF_UNIX sockets, futex waiters, holds on objects (its open file descriptions among them) and
// doorbell. All of it goes before its parent can wait for it: once the wait returns, the parent
// may end, and with it the thread that reports the death (the reaper is a thread of the parent's
// host process), so nothing may be left for after the exit is out. A pipe whose last writer was
// the child would otherwise keep that writer for ever, and its reader would never see end of file.
static void release_process(Instance *instance, int64_t host, int32_t pid) {
    kernel_instance_file_locks_reap(instance, pid);
    kernel_sysv_process_exit(instance, pid);
    if (instance->channels) kernel_channel_process_gone(instance->channels, pid, host);
    kernel_lease_process_gone(instance->leases, instance->processes, pid);
    kernel_fuse_process_gone(instance, pid);
    kernel_binder_process_gone(instance, pid);
    if (instance->unix_sockets) kernel_unix_process_gone(instance->unix_sockets, pid);
    kernel_futex_shared_process_gone(instance->futexes, pid);
    kernel_objects_process_gone(instance->objects, pid);
    kernel_perf_process_gone(instance->perf, pid);
    if (instance->wake) kernel_wake_process_gone(instance->wake->area, pid);
    kernel_mount_space_process_gone(instance, pid);
}

// What the instance's objects do once their holders are gone: the descriptions, sockets and pipe
// ends nobody holds end, and their peers see it (a pipe's reader end of file).
static void reap_released(Instance *instance) {
    kernel_instance_reap_darwin_backings(instance);
    if (instance->unix_sockets) kernel_transport_sweep_owners(instance->unix_sockets);
    kernel_udp_reap(instance);
    if (instance->reap_sockets) instance->reap_sockets(instance);
    kernel_shared_epoll_reap(instance);
    kernel_shared_fifo_reap(instance);
    kernel_pty_reap(instance); // a master its process held hangs its replica up
    kernel_instance_file_locks_reap(instance, 0); // OFD locks follow their description's last reference
}

typedef struct {
    Instance *instance;
    int64_t host;
    int32_t first; // the first process released before its exit was out
} ProcessGone;

// kernel_ptable_host_exited's release_locks: each process the death ends, before it is waitable.
static void release_before_exit(void *context, int32_t pid) {
    ProcessGone *gone = context;
    if (!gone->first) gone->first = pid;
    release_process(gone->instance, gone->host, pid);
    reap_released(gone->instance);
}

int kernel_instance_ending(Instance *instance) {
    if (!instance || !instance->processes) return 0;
    KernelPidRecord first;
    if (kernel_ptable_get(instance->processes, 1, &first)) return 1;
    return first.state != KERNEL_PID_RUNNING && first.state != KERNEL_PID_STOPPED;
}

// The table took in the end of guest process `pid` (> 0), whose host process was `host`.
static void process_went(Instance *instance, int64_t host, int32_t pid, const ProcessGone *gone) {
    // A process that ended itself (kernel_process_exit) was a zombie before its host process went:
    // what it held goes now.
    if (gone->first != pid) {
        release_process(instance, host, pid);
        reap_released(instance);
    }
    if (instance->events) {
        kernel_wake_notify(instance->wake, &instance->events->changed, GUEST_EVENT_IN);
        kernel_wake_notify(instance->wake, &instance->events->host_requests, GUEST_EVENT_IN);
    }
    if (instance->task_exits) kernel_wake_notify(instance->wake, instance->task_exits, GUEST_EVENT_IN);
}

int32_t kernel_instance_process_gone(Instance *instance, int64_t host, int status, uint64_t user_ns,
                                     uint64_t system_ns) {
    if (!instance || !instance->processes) return 0;
    keepers_process_gone(instance->keepers, host);
    ProcessGone gone = {.instance = instance, .host = host};
    KernelPidReaping unfinished;
    int32_t pid = kernel_ptable_host_exited(instance->processes, host, status, user_ns, system_ns,
                                          release_before_exit, &gone, &unfinished);
    if (pid <= 0) return 0;
    process_went(instance, host, pid, &gone);
    // The host child whose end it was taking in when it was killed (kernel_ptable_reap_begin), and
    // what that one was taking in, in turn.
    while (unfinished.pid) {
        KernelPidReaping reaping = unfinished;
        keepers_process_gone(instance->keepers, reaping.host);
        ProcessGone child = {.instance = instance, .host = reaping.host};
        int32_t ended = kernel_ptable_reaped_exited(instance->processes, &reaping, release_before_exit, &child,
                                                    &unfinished);
        if (ended > 0) process_went(instance, reaping.host, ended, &child);
    }
    return pid;
}

void kernel_instance_reap_begin(Instance *instance, int64_t reaper, int64_t child, int status) {
    if (instance && instance->processes) kernel_ptable_reap_begin(instance->processes, reaper, child, status);
}

void kernel_instance_reap_end(Instance *instance, int64_t reaper) {
    if (instance && instance->processes) kernel_ptable_reap_end(instance->processes, reaper);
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

void kernel_instance_reap_darwin_backings(Instance *instance) {
    if (!instance || !instance->release_handle) return;
    int64_t hold;
    while ((hold = kernel_object_take_retired_darwin_backing(instance->objects)) > 0)
        instance->release_handle(instance, hold);
}

int kernel_instance_register_darwin_backing(Instance *instance, uint32_t kind, int64_t handle, uint64_t size,
                                           KernelObjectKey *key, KernelObjectId *object) {
    int64_t hold;
    int error = instance->hold_handle(instance, handle, &hold);
    if (error) return error;
    *key = (KernelObjectKey){.kind = kind, .key = {(uint64_t)hold, size}};
    error = kernel_object_get(instance->objects, key, object);
    if (error) instance->release_handle(instance, hold);
    return error;
}

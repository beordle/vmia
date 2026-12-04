#include "core/instance/lease.h"
#include "core/task/clock.h"
#include "core/task/cred.h"
#include "core/errno_map.h"
#include "core/fd/fasync.h"
#include "core/fd/file_lock.h"
#include "core/instance/instance.h"
#include "core/event/kernel_lock.h"
#include "core/task/sys_cred.h"
#include "core/event/waiter.h"


enum {
    SIGIO_ = 29,
    CAP_LEASE_ = 28,
    POLL_MSG_ = 3,
    BAND_MSG = 0x441,   // POLLIN | POLLRDNORM | POLLMSG: si_band of POLL_MSG (band_table)
    MODE_TYPE = 0170000,
    MODE_REGULAR = 0100000,
    POLL_NS = 10000000, // how often a waiting breaker looks at the table again
};

// ---- The table ------------------------------------------------------------------------------------

// Where the instance has no shared memory, the process's own (lease.h).
static KernelLeaseTable own_table = {.break_time = KERNEL_LEASE_BREAK_TIME};

typedef struct {
    KernelLeaseTable *table;
    KernelProcessTable *processes; // takes the shared table's lock word; NULL for own_table
} Leases;

static Leases leases_of(const KernelProcess *process) {
    Instance *instance = process ? process->instance : NULL;
    if (instance && instance->leases && instance->processes) return (Leases){instance->leases, instance->processes};
    return (Leases){&own_table, NULL};
}

static void lock(Leases leases) {
    if (leases.processes) {
        kernel_ptable_lock_word(leases.processes, &leases.table->lock);
        return;
    }
    uint32_t free_word = 0;
    while (!atomic_compare_exchange_weak_explicit(&leases.table->lock, &free_word, 1, memory_order_acquire,
                                                  memory_order_relaxed))
        free_word = 0;
}

static void unlock(Leases leases) {
    if (leases.processes) kernel_ptable_unlock_word(&leases.table->lock);
    else atomic_store_explicit(&leases.table->lock, 0, memory_order_release);
}

// The table this process set a lease in, for kernel_lease_release and kernel_lease_owner_changed,
// which have no task: until it sets one, they cost one load.
static struct {
    _Atomic int used;
    Leases leases;
    const KernelProcess *process;
} mine;

void kernel_lease_format(KernelLeaseTable *table) {
    table->break_time = KERNEL_LEASE_BREAK_TIME;
}

static void drop(KernelLeaseTable *table, KernelLeaseRecord *record) {
    *record = (KernelLeaseRecord){0};
    atomic_fetch_sub_explicit(&table->count, 1, memory_order_relaxed);
}

// Breaks whose time is up end as Linux's time_out_leases ends them: the lease goes, or becomes
// a read lease.
static void expire(KernelLeaseTable *table, int64_t now) {
    for (size_t i = 0; i < KERNEL_LEASES; ++i) {
        KernelLeaseRecord *record = &table->records[i];
        if (!record->pid || record->target == KERNEL_LEASE_SETTLED || record->deadline_ns > now) continue;
        if (record->target == LINUX_F_UNLCK) {
            drop(table, record);
        } else {
            record->type = LINUX_F_RDLCK;
            record->target = KERNEL_LEASE_SETTLED;
        }
    }
}

static KernelLeaseRecord *find(KernelLeaseTable *table, int32_t pid, const GuestFileDescription *file) {
    for (size_t i = 0; i < KERNEL_LEASES; ++i) {
        KernelLeaseRecord *record = &table->records[i];
        if (record->pid && record->pid == pid && record->description == (uint64_t)(uintptr_t)file) return record;
    }
    return NULL;
}

// Takes the description's owner and signal into its lease's record.
static void follow_owner(KernelLeaseRecord *record, GuestFileDescription *file) {
    const GuestFileAsync *async = guest_file_async(file);
    record->owner_type = async->owner_type;
    record->owner = async->owner;
    record->signal = async->signal;
}

// ---- F_SETLEASE and F_GETLEASE ----------------------------------------------------------------------

static int stat_of(const GuestFdResource *resource, KernelStat *out) {
    if (!resource->ops || !resource->ops->stat) return -LINUX_EINVAL;
    return resource->ops->stat(resource->metadata, out);
}

static int access_mode(const GuestFdResource *resource) {
    int flags = resource->ops && resource->ops->get_flags ? resource->ops->get_flags(resource->metadata) : KOPEN_RDWR;
    return flags < 0 ? KOPEN_RDWR : flags & (int)KOPEN_ACCMODE;
}

// Linux's check_conflicting_open, among this process's descriptions (lease.h): a read lease
// needs the file open for writing nowhere, the caller's own description included; a write lease
// needs no other description of it.
static int conflicting_open(GuestFdTable *files, const GuestFileDescription *self, const KernelStat *file, int type) {
    for (int fd = 0; fd < GUEST_FD_LIMIT; ++fd) {
        GuestFileDescription *other = files->entries[fd].file;
        if (!other || (other == self && type == LINUX_F_WRLCK)) continue;
        const GuestFdResource *resource = guest_file_resource(other);
        if (type == LINUX_F_RDLCK && access_mode(resource) == KOPEN_RDONLY) continue;
        KernelStat status;
        if (!stat_of(resource, &status) && status.dev == file->dev && status.ino == file->ino) return -LINUX_EAGAIN;
    }
    return 0;
}

static int64_t get_lease(Leases leases, int32_t pid, const GuestFileDescription *file) {
    lock(leases);
    expire(leases.table, kernel_clock_monotonic_ns());
    const KernelLeaseRecord *record = find(leases.table, pid, file);
    int type = !record ? LINUX_F_UNLCK : record->target != KERNEL_LEASE_SETTLED ? record->target : record->type;
    unlock(leases);
    return type;
}

// generic_add_lease: a new lease on the file, or a change of the description's own.
static int add_lease(Leases leases, int32_t pid, GuestFileDescription *file, const KernelStat *status, int type,
                     int fd) {
    KernelLeaseTable *table = leases.table;
    lock(leases);
    expire(table, kernel_clock_monotonic_ns());
    KernelLeaseRecord *own = NULL, *free_record = NULL;
    int error = 0;
    for (size_t i = 0; i < KERNEL_LEASES && !error; ++i) {
        KernelLeaseRecord *record = &table->records[i];
        if (!record->pid) {
            if (!free_record) free_record = record;
            continue;
        }
        if (record->dev != status->dev || record->ino != status->ino) continue;
        if (record->pid == pid && record->description == (uint64_t)(uintptr_t)file) {
            own = record;
            continue;
        }
        // No write lease beside another's lease, and no new lease while another is being removed.
        if (type == LINUX_F_WRLCK || record->target == LINUX_F_UNLCK) error = -LINUX_EAGAIN;
    }
    if (!error && !own) {
        if (!free_record) {
            error = -LINUX_ENOLCK;
        } else {
            own = free_record;
            *own = (KernelLeaseRecord){.dev = status->dev, .ino = status->ino,
                                       .description = (uint64_t)(uintptr_t)file, .pid = pid,
                                       .target = KERNEL_LEASE_SETTLED};
            atomic_fetch_add_explicit(&table->count, 1, memory_order_relaxed);
        }
    }
    if (!error) {
        own->type = (uint8_t)type;
        // A downgrade to a read lease is what a pending downgrade asks for (lease_clear_pending).
        if (type == LINUX_F_RDLCK && own->target == LINUX_F_RDLCK) own->target = KERNEL_LEASE_SETTLED;
        own->fd = fd;
        follow_owner(own, file);
    }
    unlock(leases);
    return error;
}

// generic_delete_lease: EAGAIN when the description holds none.
static int remove_lease(Leases leases, int32_t pid, const GuestFileDescription *file) {
    lock(leases);
    KernelLeaseRecord *record = find(leases.table, pid, file);
    if (record) drop(leases.table, record);
    unlock(leases);
    return record ? 0 : -LINUX_EAGAIN;
}

int64_t kernel_lease_fcntl(KernelTask *task, GuestFdTable *files, int fd, unsigned command, uint64_t argument) {
    GuestFileDescription *file = guest_fd_file(files, fd);
    if (!file) return -LINUX_EBADF;
    const KernelProcess *process = task ? task->process : NULL;
    int32_t pid = process ? process->pid : 0;
    Leases leases = leases_of(process);
    if (command == LINUX_F_GETLEASE) return get_lease(leases, pid, file);
    int type = (int)(uint32_t)argument;
    if (type != LINUX_F_RDLCK && type != LINUX_F_WRLCK && type != LINUX_F_UNLCK) return -LINUX_EINVAL;
    KernelStat status;
    if (stat_of(guest_file_resource(file), &status)) return -LINUX_EINVAL;
    // vfs_setlease: the file's owner, or CAP_LEASE; then a regular file.
    const KernelCredentials *cred = kernel_cred_current();
    if (cred && status.uid != cred->fsuid && !kernel_cred_capable(cred, CAP_LEASE_)) return -LINUX_EACCES;
    if ((status.mode & MODE_TYPE) != MODE_REGULAR) return -LINUX_EINVAL;
    if (type == LINUX_F_UNLCK) {
        int error = remove_lease(leases, pid, file);
        if (!error) kernel_fasync_disown(file); // lease_modify: f_delown, and signum 0
        return error;
    }
    int error = conflicting_open(files, file, &status, type);
    if (error) return error;
    // lease_setup: the caller's process owns the description unless something does already.
    if (task) kernel_fasync_claim(task, file);
    error = add_lease(leases, pid, file, &status, type, fd);
    if (!error && !atomic_load_explicit(&mine.used, memory_order_acquire)) {
        mine.leases = leases;
        mine.process = process;
        atomic_store_explicit(&mine.used, 1, memory_order_release);
    }
    return error;
}

// ---- Breaking -------------------------------------------------------------------------------------

typedef struct {
    int32_t owner_type, owner;
    LinuxSignalfdSiginfo info;
} Notice;

// Whether a lease of `type` stands in the way of an open for writing (`write`) or reading.
static int conflicts(const KernelLeaseRecord *record, int write) { return write || record->type == LINUX_F_WRLCK; }

// __break_lease: the conflicting leases that are not being broken in this way yet start
// breaking, and their holders' signals go into notices (at most KERNEL_LEASES). Returns how many
// notices; *remaining says whether any lease is still in the way, and *deadline is then the
// earliest end of their breaks.
static size_t start_breaks(KernelLeaseTable *table, const KernelStat *status, int write, int64_t now,
                           Notice *notices, int *remaining, int64_t *deadline) {
    size_t count = 0;
    *remaining = 0;
    int64_t end = now + (int64_t)table->break_time * 1000000000;
    for (size_t i = 0; i < KERNEL_LEASES; ++i) {
        KernelLeaseRecord *record = &table->records[i];
        if (!record->pid || record->dev != status->dev || record->ino != status->ino || !conflicts(record, write))
            continue;
        if (write ? record->target != LINUX_F_UNLCK : record->target == KERNEL_LEASE_SETTLED) {
            record->target = write ? LINUX_F_UNLCK : LINUX_F_RDLCK;
            record->deadline_ns = end;
            Notice *notice = &notices[count++];
            *notice = (Notice){.owner_type = record->owner_type, .owner = record->owner,
                               .info = {.ssi_signo = SIGIO_, .ssi_code = KERNEL_FASYNC_SI_KERNEL}};
            if (record->signal)
                notice->info = (LinuxSignalfdSiginfo){.ssi_signo = (uint32_t)record->signal, .ssi_code = POLL_MSG_,
                                                      .ssi_fd = record->fd, .ssi_band = BAND_MSG};
        }
        if (!*remaining || record->deadline_ns < *deadline) *deadline = record->deadline_ns;
        *remaining = 1;
    }
    return count;
}

int kernel_lease_break(KernelTask *task, const GuestFdResource *resource, uint64_t kflags) {
    Leases leases = leases_of(task ? task->process : NULL);
    KernelLeaseTable *table = leases.table;
    if (!atomic_load_explicit(&table->count, memory_order_acquire) || (kflags & KOPEN_PATH)) return 0;
    KernelStat status;
    if (stat_of(resource, &status) || (status.mode & MODE_TYPE) != MODE_REGULAR) return 0;
    int write = (kflags & KOPEN_ACCMODE) != KOPEN_RDONLY || (kflags & KOPEN_TRUNC);
    // Wait for the holders to give way, or for the breaks to time out. The holders live in other
    // processes as often as not, so the table is looked at again every POLL_NS; a lease that came
    // in the way meanwhile is broken too.
    int result = 0, waiting = 0;
    KernelThreadBlocker blocker;
    for (;;) {
        Notice notices[KERNEL_LEASES];
        int remaining;
        int64_t deadline = 0;
        lock(leases);
        int64_t now = kernel_clock_monotonic_ns();
        expire(table, now);
        size_t count = start_breaks(table, &status, write, now, notices, &remaining, &deadline);
        unlock(leases);
        for (size_t i = 0; i < count && task; ++i)
            kernel_fasync_send(task, notices[i].owner_type, notices[i].owner, &notices[i].info);
        if (!remaining) break;
        if (kflags & KOPEN_NONBLOCK) {
            result = -LINUX_EAGAIN; // EWOULDBLOCK, with the break started
            break;
        }
        if (!waiting) {
            kernel_blocker_init(&blocker);
            kernel_block_begin(task);
            waiting = 1;
        }
        kernel_blocker_reset(&blocker);
        if (kernel_blocker_wait_interruptible(&blocker, deadline < now + POLL_NS ? deadline : now + POLL_NS) ==
            -LINUX_EINTR) {
            result = -LINUX_EINTR;
            break;
        }
    }
    if (waiting) {
        kernel_block_end(task);
        kernel_blocker_destroy(&blocker);
    }
    return result;
}

// ---- The holder's side ----------------------------------------------------------------------------

void kernel_lease_owner_changed(GuestFileDescription *file) {
    if (!atomic_load_explicit(&mine.used, memory_order_acquire)) return;
    lock(mine.leases);
    KernelLeaseRecord *record = find(mine.leases.table, mine.process ? mine.process->pid : 0, file);
    if (record) follow_owner(record, file);
    unlock(mine.leases);
}

void kernel_lease_release(const GuestFileDescription *file) {
    if (!atomic_load_explicit(&mine.used, memory_order_acquire)) return;
    lock(mine.leases);
    KernelLeaseRecord *record = find(mine.leases.table, mine.process ? mine.process->pid : 0, file);
    if (record) drop(mine.leases.table, record);
    unlock(mine.leases);
}

void kernel_lease_process_gone(KernelLeaseTable *table, KernelProcessTable *processes, int32_t pid) {
    if (!table || !atomic_load_explicit(&table->count, memory_order_acquire)) return;
    Leases leases = {table, processes};
    lock(leases);
    for (size_t i = 0; i < KERNEL_LEASES; ++i)
        if (table->records[i].pid == pid) drop(table, &table->records[i]);
    unlock(leases);
}

uint32_t kernel_lease_break_time(Instance *instance) {
    return instance && instance->leases ? instance->leases->break_time : own_table.break_time;
}

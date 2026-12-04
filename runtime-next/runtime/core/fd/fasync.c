#include "core/fd/fasync.h"
#include "core/errno_map.h"
#include "core/event/kernel_lock.h"
#include "core/instance/lease.h"
#include "core/instance/process_table.h"
#include "core/task/sys_process.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

enum { SIGIO_ = 29, SIGURG_ = 23, SIGNAL_MAX = 64 };

// ---- fcntl ----------------------------------------------------------------------------------------

// What kill's pid is for process group `group`: -group, or 0 for the caller's own, which is how
// kill names group 1 (-1 is every process). -1 for group 1 when it is another's: none.
static int32_t group_target(KernelTask *task, int32_t group) {
    KernelPidRecord caller;
    KernelProcessTable *table = kernel_process_table(task->process);
    if (!kernel_ptable_get(table, task->process->pid, &caller) && caller.pgid == group) return 0;
    return group == 1 ? -1 : -group;
}

// Whether the owner exists, as f_setown asks (ESRCH otherwise). Without a process table, any.
static int owner_exists(KernelTask *task, int32_t type, int32_t id) {
    KernelProcessTable *table = kernel_process_table(task->process);
    if (!table || !id) return 1;
    KernelSignalTarget target;
    if (type == LINUX_F_OWNER_TID) return !kernel_ptable_thread_target(table, 0, id, &target);
    int32_t pid = type == LINUX_F_OWNER_PGRP ? group_target(task, id) : id;
    return pid != -1 && kernel_ptable_kill_targets(table, task->process->pid, pid, &target, 1) > 0;
}

// Has the host watch the file as its state says (HostAsync.watch). A host that cannot watch it
// leaves it as a Linux file without a fasync operation: it never signals.
static int watch(KernelTask *task, GuestFileDescription *file, int async) {
    const Host *host = task->process->host;
    if (!host || !host->async || !host->async->watch) return 0;
    int error = host->async->watch(guest_file_resource(file), async);
    return error == -LINUX_ENOTSUP ? 0 : error;
}

static int64_t set_owner(KernelTask *task, GuestFileDescription *file, int32_t type, int32_t id) {
    if (!owner_exists(task, type, id)) return -LINUX_ESRCH;
    GuestFileAsync *async = guest_file_async(file);
    async->owner_type = type;
    async->owner = id;
    watch(task, file, async->async); // SIGURG goes to the owner without O_ASYNC
    kernel_lease_owner_changed(file);
    return 0;
}

void kernel_fasync_claim(KernelTask *task, GuestFileDescription *file) {
    if (!guest_file_async(file)->owner) set_owner(task, file, LINUX_F_OWNER_PID, task->process->pid);
}

void kernel_fasync_disown(GuestFileDescription *file) {
    GuestFileAsync *async = guest_file_async(file);
    async->owner_type = LINUX_F_OWNER_PID;
    async->owner = 0;
    async->signal = 0;
}

int64_t kernel_fasync_fcntl(KernelTask *task, GuestFdTable *table, const GuestMemory *memory, int fd,
                            unsigned command, uint64_t argument) {
    GuestFileDescription *file = guest_fd_file(table, fd);
    if (!file) return -LINUX_EBADF;
    GuestFileAsync *async = guest_file_async(file);
    struct {
        int32_t type, pid;
    } owner;
    switch (command) {
    case LINUX_F_SETOWN: {
        int32_t who = (int32_t)argument;
        if (who == INT32_MIN) return -LINUX_EINVAL;
        return who < 0 ? set_owner(task, file, LINUX_F_OWNER_PGRP, -who) : set_owner(task, file, LINUX_F_OWNER_PID, who);
    }
    case LINUX_F_GETOWN: return async->owner_type == LINUX_F_OWNER_PGRP ? -(int64_t)async->owner : async->owner;
    case LINUX_F_SETOWN_EX:
        if (guest_copy_in(memory, argument, &owner, sizeof(owner))) return -LINUX_EFAULT;
        if (owner.type != LINUX_F_OWNER_TID && owner.type != LINUX_F_OWNER_PID && owner.type != LINUX_F_OWNER_PGRP)
            return -LINUX_EINVAL;
        if (owner.pid < 0) return -LINUX_ESRCH;
        return set_owner(task, file, owner.type, owner.pid);
    case LINUX_F_GETOWN_EX:
        owner.type = async->owner_type;
        owner.pid = async->owner;
        return guest_copy_out(memory, argument, &owner, sizeof(owner)) ? -LINUX_EFAULT : 0;
    case LINUX_F_SETSIG:
        if (argument > SIGNAL_MAX) return -LINUX_EINVAL;
        async->signal = (int32_t)argument;
        kernel_lease_owner_changed(file);
        return 0;
    case LINUX_F_GETSIG: return async->signal;
    default: return -LINUX_EINVAL;
    }
}

int kernel_fasync_set(KernelTask *task, GuestFdTable *table, int fd, int on) {
    GuestFileDescription *file = guest_fd_file(table, fd);
    if (!file) return -LINUX_EBADF;
    GuestFileAsync *async = guest_file_async(file);
    int error = watch(task, file, on);
    if (error) return error;
    async->async = on;
    if (on) async->fd = fd; // the descriptor the siginfo names (fasync_helper's fa_fd)
    return 0;
}

int kernel_fasync_on(GuestFdTable *table, int fd) {
    GuestFileDescription *file = guest_fd_file(table, fd);
    return file && guest_file_async(file)->async;
}

// ---- Sending ---------------------------------------------------------------------------------------

typedef struct {
    int32_t owner_type, owner;
    LinuxSignalfdSiginfo info;
} Sending;

typedef enum { READY, URGENT, OVERFLOW } Change;

// What `change` of `file` sends, if anything, in *out.
static int signal_for(GuestFileDescription *file, Change change, int32_t code, int64_t band, Sending *out) {
    const GuestFileAsync *async = guest_file_async(file);
    if (!async->owner || (change != URGENT && !async->async)) return 0;
    *out = (Sending){.owner_type = async->owner_type, .owner = async->owner,
                     .info = {.ssi_signo = SIGIO_, .ssi_code = KERNEL_FASYNC_SI_KERNEL}};
    if (change == URGENT) {
        out->info.ssi_signo = SIGURG_;
    } else if (change == READY && async->signal) {
        out->info = (LinuxSignalfdSiginfo){.ssi_signo = (uint32_t)async->signal, .ssi_code = code,
                                           .ssi_fd = async->fd, .ssi_band = (uint32_t)band};
    }
    return 1;
}

// Sends what `change` of the files `match` names (any with no `match`) sends, each open file
// description once, with the FD locks `task` holds let go of meanwhile.
static void send_changes(KernelTask *task, GuestFdTable *table, KernelFasyncMatch match, void *context, Change change,
                         int32_t code, int64_t band) {
    Sending *sendings = NULL;
    GuestFileDescription **seen = NULL;
    size_t count = 0, capacity = 0;
    for (int fd = 0; fd < GUEST_FD_LIMIT; ++fd) {
        GuestFileDescription *file = table->entries[fd].file;
        if (!file || (match && !match(guest_file_resource(file), context))) continue;
        int again = 0;
        for (size_t index = 0; index < count && !again; ++index) again = seen[index] == file;
        Sending sending;
        if (again || !signal_for(file, change, code, band, &sending)) continue;
        if (count == capacity) {
            size_t grown = capacity ? 2 * capacity : 8;
            Sending *more = realloc(sendings, grown * sizeof(*sendings));
            if (more) sendings = more;
            GuestFileDescription **more_seen = more ? realloc(seen, grown * sizeof(*seen)) : NULL;
            if (more_seen) seen = more_seen;
            if (!more || !more_seen) break;
            capacity = grown;
        }
        seen[count] = file;
        sendings[count++] = sending;
    }
    free(seen);
    if (!count) {
        free(sendings);
        return;
    }
    kernel_block_begin(task); // once for all of them: the pairs in kernel_fasync_send nest
    for (size_t index = 0; index < count; ++index)
        kernel_fasync_send(task, sendings[index].owner_type, sendings[index].owner, &sendings[index].info);
    kernel_block_end(task);
    free(sendings);
}

void kernel_fasync_send(KernelTask *task, int32_t owner_type, int32_t owner, const LinuxSignalfdSiginfo *info) {
    if (!owner || !kernel_process_table(task->process)) return;
    kernel_block_begin(task);
    int32_t target = owner_type == LINUX_F_OWNER_PGRP ? group_target(task, owner) : owner;
    if (owner_type == LINUX_F_OWNER_TID)
        kernel_process_signal(task, HOST_SIGNAL_THREAD, target, 0, info);
    else if (target != -1)
        kernel_process_signal(task, HOST_SIGNAL_PROCESS, target, 0, info);
    kernel_block_end(task);
}

void kernel_fasync_ready(KernelTask *task, GuestFdTable *table, KernelFasyncMatch match, void *context,
                         int32_t code, int64_t band) {
    send_changes(task, table, match, context, READY, code, band);
}

void kernel_fasync_urgent(KernelTask *task, GuestFdTable *table, KernelFasyncMatch match, void *context) {
    send_changes(task, table, match, context, URGENT, 0, 0);
}

void kernel_fasync_overflow(KernelTask *task, GuestFdTable *table) {
    send_changes(task, table, NULL, NULL, OVERFLOW, 0, 0);
}

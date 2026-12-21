#include "core/fd/fasync.h"
#include "core/linux_errno.h"
#include "core/event/kernel_lock.h"
#include "core/instance/lease.h"
#include "core/instance/process_table.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_process.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

enum { SIGIO_ = 29, SIGURG_ = 23, SIGNAL_MAX = 64 };

// ---- fcntl ----------------------------------------------------------------------------------------

static int direct_target(KernelProcessTable *table, int32_t type, int32_t id, KernelSignalTarget *target) {
    return !kernel_ptable_thread_target(table, type == LINUX_F_OWNER_PID ? id : 0, id, target);
}

// Resolve the numeric name once at registration. A process can form its own group later.
static uint64_t owner_identity(KernelProcessTable *table, int32_t type, int32_t id) {
    KernelSignalTarget target;
    if (type == LINUX_F_OWNER_PGRP && kernel_ptable_group_targets(table, id, &target, 1) > 0)
        return target.group_identity;
    return direct_target(table, LINUX_F_OWNER_TID, id, &target) ? target.identity : 0;
}

static int matches_owner(const GuestFileAsync *owner, const KernelSignalTarget *target) {
    uint64_t identity = owner->owner_type == LINUX_F_OWNER_PGRP ? target->group_identity : target->identity;
    return owner->owner_identity && owner->owner_identity == identity;
}

static int32_t current_owner(KernelProcessTable *table, const GuestFileAsync *owner) {
    if (!table || !owner->owner) return owner->owner;
    KernelSignalTarget target;
    int found = owner->owner_type == LINUX_F_OWNER_PGRP
                    ? kernel_ptable_group_targets(table, owner->owner, &target, 1) > 0
                    : direct_target(table, owner->owner_type, owner->owner, &target);
    return found && matches_owner(owner, &target) ? owner->owner : 0;
}

// Whether the file sends its own signals: a core object's (KernelFileOps.async_state), or one that
// says it does now (KernelFileOps.async_changed).
static int signals_itself(const GuestFdResource *resource) {
    if (!resource->ops) return 0;
    return resource->ops->async_state ||
           (resource->ops->async_changed && resource->ops->async_changed(resource->metadata, NULL));
}

// Has the host watch the file as its state says (HostAsync.watch). A host that cannot watch it
// leaves it as a Linux file without a fasync operation: it never signals.
static int watch(KernelTask *task, GuestFileDescription *file, int async) {
    const Host *host = task->process->host;
    const GuestFdResource *resource = guest_file_resource(file);
    if (signals_itself(resource) || !host || !host->async || !host->async->watch) return 0;
    int error = host->async->watch(task->process, resource, async);
    return error == -LINUX_ENOTSUP ? 0 : error;
}

void kernel_fasync_update(GuestFileAsync *state, const GuestFileAsync *values, unsigned fields) {
    if (fields & GUEST_ASYNC_OWNER) {
        state->owner_type = values->owner_type;
        state->owner = values->owner;
        state->owner_uid = values->owner_uid;
        state->owner_euid = values->owner_euid;
        state->owner_identity = values->owner_identity;
    }
    if (fields & GUEST_ASYNC_SIGNAL) state->signal = values->signal;
    if (fields & GUEST_ASYNC_ENABLE) {
        if (values->async && !state->async) state->fd = values->fd;
        state->async = values->async;
    }
}

static GuestFileAsync async_state(GuestFileDescription *file, GuestFileAsync state, unsigned fields) {
    const GuestFdResource *resource = guest_file_resource(file);
    if (resource->ops && resource->ops->async_state) {
        resource->ops->async_state(resource->metadata, &state, fields);
        return state;
    }
    GuestFileAsync *local = guest_file_async(file);
    kernel_fasync_update(local, &state, fields);
    if (fields && resource->ops && resource->ops->async_changed) resource->ops->async_changed(resource->metadata, local);
    return *local;
}

static GuestFileAsync get_async(GuestFileDescription *file) {
    return async_state(file, (GuestFileAsync){0}, 0);
}

static int64_t set_owner(KernelTask *task, GuestFileDescription *file, int32_t type, int32_t id) {
    KernelProcessTable *table = kernel_process_table(task->process);
    uint64_t identity = table && id ? owner_identity(table, type, id) : 0;
    if (table && id && !identity) return -LINUX_ESRCH;
    const KernelCredentials *cred = kernel_task_cred(task);
    GuestFileAsync owner = {.owner_type = type, .owner = id, .owner_uid = cred->uid, .owner_euid = cred->euid,
                            .owner_identity = identity};
    GuestFileAsync async = async_state(file, owner, GUEST_ASYNC_OWNER);
    watch(task, file, async.async); // SIGURG goes to the owner without O_ASYNC
    kernel_lease_owner_changed(file);
    return 0;
}

void kernel_fasync_claim(KernelTask *task, GuestFileDescription *file) {
    if (!get_async(file).owner) set_owner(task, file, LINUX_F_OWNER_PID, task->process->pid);
}

void kernel_fasync_disown(GuestFileDescription *file) {
    async_state(file, (GuestFileAsync){.owner_type = LINUX_F_OWNER_PID}, GUEST_ASYNC_OWNER | GUEST_ASYNC_SIGNAL);
}

int64_t kernel_fasync_fcntl(KernelTask *task, GuestFdTable *table, const GuestMemory *memory, int fd,
                            unsigned command, uint64_t argument) {
    GuestFileDescription *file = guest_fd_file(table, fd);
    if (!file) return -LINUX_EBADF;
    struct {
        int32_t type, pid;
    } owner;
    switch (command) {
    case LINUX_F_SETOWN: {
        int32_t who = (int32_t)argument;
        if (who == INT32_MIN) return -LINUX_EINVAL;
        return who < 0 ? set_owner(task, file, LINUX_F_OWNER_PGRP, -who) : set_owner(task, file, LINUX_F_OWNER_PID, who);
    }
    case LINUX_F_GETOWN: {
        GuestFileAsync async = get_async(file);
        int32_t pid = current_owner(kernel_process_table(task->process), &async);
        return async.owner_type == LINUX_F_OWNER_PGRP ? -(int64_t)pid : pid;
    }
    case LINUX_F_SETOWN_EX:
        if (guest_copy_in(memory, argument, &owner, sizeof(owner))) return -LINUX_EFAULT;
        if (owner.type != LINUX_F_OWNER_TID && owner.type != LINUX_F_OWNER_PID && owner.type != LINUX_F_OWNER_PGRP)
            return -LINUX_EINVAL;
        if (owner.pid < 0) return -LINUX_ESRCH;
        return set_owner(task, file, owner.type, owner.pid);
    case LINUX_F_GETOWN_EX: {
        GuestFileAsync async = get_async(file);
        owner.type = async.owner_type;
        owner.pid = current_owner(kernel_process_table(task->process), &async);
        return guest_copy_out(memory, argument, &owner, sizeof(owner)) ? -LINUX_EFAULT : 0;
    }
    case LINUX_F_SETSIG:
        if (argument > SIGNAL_MAX) return -LINUX_EINVAL;
        async_state(file, (GuestFileAsync){.signal = (int32_t)argument}, GUEST_ASYNC_SIGNAL);
        kernel_lease_owner_changed(file);
        return 0;
    case LINUX_F_GETSIG: return get_async(file).signal;
    default: return -LINUX_EINVAL;
    }
}

int kernel_fasync_set(KernelTask *task, GuestFdTable *table, int fd, int on) {
    GuestFileDescription *file = guest_fd_file(table, fd);
    if (!file) return -LINUX_EBADF;
    const GuestFdResource *resource = guest_file_resource(file);
    if (!resource->ops || !resource->ops->async_state) {
        if (get_async(file).async == on) return 0;
        int error = watch(task, file, on);
        if (error) return error;
    }
    async_state(file, (GuestFileAsync){.async = on, .fd = fd}, GUEST_ASYNC_ENABLE);
    return 0;
}

int kernel_fasync_on(GuestFdTable *table, int fd) {
    GuestFileDescription *file = guest_fd_file(table, fd);
    return file && get_async(file).async;
}

int kernel_fasync_file_on(GuestFileDescription *file) { return get_async(file).async; }

void kernel_fasync_restore_owner(KernelProcessTable *table, GuestFileAsync *owner, int legacy) {
    if (!owner->owner) return;
    uint64_t identity = table ? owner_identity(table, owner->owner_type, owner->owner) : 0;
    if (legacy) owner->owner_identity = identity;
    if (identity && owner->owner_identity == identity) return;
    owner->owner = 0;
    owner->owner_identity = 0;
}

// ---- Sending ---------------------------------------------------------------------------------------

typedef struct {
    GuestFileAsync owner;
    LinuxSignalfdSiginfo info;
} Sending;

typedef enum { READY, URGENT, OVERFLOW } Change;

// What `change` of `file` sends, if anything, in *out.
static int signal_for(const GuestFileAsync *async, Change change, int32_t code, int64_t band, Sending *out) {
    if (!async->owner || (change != URGENT && !async->async)) return 0;
    *out = (Sending){.owner = *async,
                     .info = {.ssi_signo = SIGIO_, .ssi_code = KERNEL_FASYNC_SI_KERNEL}};
    if (change == URGENT) {
        out->info.ssi_signo = SIGURG_;
    } else if (change == READY && async->signal) {
        out->info = (LinuxSignalfdSiginfo){.ssi_signo = (uint32_t)async->signal,
                                           .ssi_code = kernel_siginfo_poll_code(async->signal, code),
                                           .ssi_fd = async->fd, .ssi_band = (uint32_t)band};
    }
    return 1;
}

static int64_t post_resolved(KernelProcessTable *table, KernelTask *task, const KernelSignalTarget *target,
                             int to_thread, const LinuxSignalfdSiginfo *info) {
    return kernel_process_queue_signal(table, task, target, to_thread ? target->id : 0, info);
}

static void post_async(KernelProcessTable *table, KernelTask *task, const KernelSignalTarget *target,
                       const GuestFileAsync *owner, const LinuxSignalfdSiginfo *info) {
    int to_thread = owner->owner_type == LINUX_F_OWNER_TID;
    if (!matches_owner(owner, target) || target->zombie || !target->host) return;
    if (owner->owner_euid && owner->owner_euid != target->uid && owner->owner_euid != target->suid &&
        owner->owner_uid != target->uid && owner->owner_uid != target->suid) return;
    if (post_resolved(table, task, target, to_thread, info) == -LINUX_EAGAIN && owner->signal &&
        info->ssi_signo == (uint32_t)owner->signal && info->ssi_code != KERNEL_FASYNC_SI_KERNEL) {
        LinuxSignalfdSiginfo plain = {.ssi_signo = SIGIO_, .ssi_code = KERNEL_FASYNC_SI_KERNEL};
        post_resolved(table, task, target, to_thread, &plain);
    }
}

static void post_owner(KernelProcessTable *table, KernelTask *task, const GuestFileAsync *owner,
                       const LinuxSignalfdSiginfo *info) {
    if (!owner->owner_identity) return;
    if (owner->owner_type != LINUX_F_OWNER_PGRP) {
        KernelSignalTarget target;
        if (direct_target(table, owner->owner_type, owner->owner, &target))
            post_async(table, task, &target, owner, info);
        return;
    }
    KernelSignalTarget *targets = malloc(KERNEL_PID_SLOTS * sizeof(*targets));
    if (!targets) return;
    int count = kernel_ptable_group_targets(table, owner->owner, targets, KERNEL_PID_SLOTS);
    for (int i = 0; i < count; ++i) post_async(table, task, &targets[i], owner, info);
    free(targets);
}

void kernel_fasync_notify(KernelProcessTable *table, const GuestFileAsync *list, size_t count,
                         int32_t code, int64_t band) {
    if (!table) return;
    for (size_t i = 0; i < count; ++i) {
        const GuestFileAsync *owner = &list[i];
        Sending sending;
        if (signal_for(owner, READY, code, band, &sending))
            post_owner(table, NULL, owner, &sending.info);
    }
}

void kernel_fasync_urgent_notify(KernelProcessTable *table, const GuestFileAsync *list, size_t count) {
    if (!table) return;
    for (size_t i = 0; i < count; ++i) {
        Sending sending;
        if (signal_for(&list[i], URGENT, 0, 0, &sending)) post_owner(table, NULL, &list[i], &sending.info);
    }
}

// Sends what `change` of the files `match` names (any with no `match`) sends, each open file
// description once, with the FD locks `task` holds let go of meanwhile.
static void send_changes(KernelTask *task, GuestFdTable *table, KernelFasyncMatch match, void *context, Change change,
                         int32_t code, int64_t band) {
    KernelProcessTable *processes = kernel_process_table(task->process);
    if (!processes) return;
    Sending *sendings = NULL;
    GuestFileDescription **seen = NULL;
    size_t count = 0, capacity = 0;
    for (int fd = guest_fd_next(table, 0); fd >= 0; fd = guest_fd_next(table, fd + 1)) {
        GuestFileDescription *file = guest_fd_file(table, fd);
        const GuestFdResource *resource = guest_file_resource(file);
        if (!resource || signals_itself(resource) || (match && !match(resource, context))) continue;
        int again = 0;
        for (size_t index = 0; index < count && !again; ++index) again = seen[index] == file;
        Sending sending;
        if (again || !signal_for(guest_file_async(file), change, code, band, &sending)) continue;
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
    kernel_block_begin(task);
    for (size_t index = 0; index < count; ++index)
        post_owner(processes, task, &sendings[index].owner, &sendings[index].info);
    kernel_block_end(task);
    free(sendings);
}

void kernel_fasync_send(KernelTask *task, const GuestFileAsync *owner, const LinuxSignalfdSiginfo *info) {
    KernelProcessTable *table = kernel_process_table(task->process);
    if (!owner->owner_identity || !table) return;
    kernel_block_begin(task);
    post_owner(table, task, owner, info);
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

int kernel_fasync_set_up(const GuestFileAsync *async) {
    return async->async || async->owner || async->owner_type != LINUX_F_OWNER_TID || async->signal;
}

static void put_le(uint8_t *out, uint64_t value, size_t bytes) {
    for (size_t i = 0; i < bytes; ++i) out[i] = (uint8_t)(value >> (8 * i));
}

static uint64_t get_le(const uint8_t *in, size_t bytes) {
    uint64_t value = 0;
    for (size_t i = 0; i < bytes; ++i) value |= (uint64_t)in[i] << (8 * i);
    return value;
}

void kernel_fasync_encode(const GuestFileAsync *async, uint8_t out[KERNEL_FASYNC_RECORD]) {
    out[0] = (uint8_t)async->async;
    out[1] = (uint8_t)async->owner_type;
    out[2] = (uint8_t)async->signal;
    put_le(out + 3, (uint32_t)async->owner, 4);
    put_le(out + 7, (uint32_t)async->fd, 4);
    put_le(out + 11, async->owner_uid, 4);
    put_le(out + 15, async->owner_euid, 4);
    put_le(out + 19, async->owner_identity, 8);
}

int kernel_fasync_decode(const uint8_t *in, int identity, GuestFileAsync *async) {
    *async = (GuestFileAsync){0};
    uint32_t owner = (uint32_t)get_le(in + 3, 4), fd = (uint32_t)get_le(in + 7, 4);
    if (in[0] > 1 || in[1] > LINUX_F_OWNER_PGRP || in[2] > 64 || owner > INT32_MAX || fd >= GUEST_FD_LIMIT)
        return -LINUX_EINVAL;
    async->async = in[0];
    async->owner_type = in[1];
    async->signal = in[2];
    async->owner = (int32_t)owner;
    async->fd = (int32_t)fd;
    async->owner_uid = (uint32_t)get_le(in + 11, 4);
    async->owner_euid = (uint32_t)get_le(in + 15, 4);
    if (identity) async->owner_identity = get_le(in + 19, 8);
    return 0;
}

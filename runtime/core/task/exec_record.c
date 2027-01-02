#include "core/task/exec_record.h"
#include "core/task/timer.h"
#include "core/task/seccomp.h"
#include "core/linux_errno.h"
#include "core/event/epoll.h"
#include "core/task/shared_file.h"
#include "core/fs/tmpfs.h"
#include "core/fs/mount_space.h"
#include "core/host.h"
#include "core/instance/instance.h"
#include "core/net/unix_socket.h"
#include "core/net/socket.h"
#include "core/fd/sys_file.h"
#include "core/task/ptrace.h"
#include "core/task/sys_process.h"
#include "core/task/sys_signal.h"
#include "core/task/pidfd.h"
#include "core/task/signalfd.h"
#include "core/task/vfork.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

// The stream's sections.
enum {
    HANDOFF_DESCRIPTOR = 1, // u32 fd, u32 descriptor flags, then the open file (put_file)
    HANDOFF_PROCESS,        // the exec record's process: pid, AT_SECURE, mask, umask, cwd, dispositions
    HANDOFF_PROGRAM,        // the exec record's program: paths, argv, envp, then the file (PROGRAM_*)
    HANDOFF_MOUNTS,         // first: the mount namespace (kernel_mount_space_index), u32 index, u32 inode
};

// How the program's file travels: open, as a descriptor's does, or else by its path, which the new
// worker opens again and takes only when it is the same file (its identity).
// In HANDOFF_DESCRIPTOR's flags, beside GUEST_FD_*, and in PROGRAM_OPEN: the open file has GuestFdResource.read_only.
static const uint32_t DESCRIPTOR_READ_ONLY = 1u << 31;

enum {
    PROGRAM_OPEN = 1, // then the open file (put_file)
    PROGRAM_NAMED,    // then u64 device, inode, size, mtime (s, ns), ctime (s, ns)
};

// How an open file travels.
enum {
    FILE_SHARED = 1, // the open file description of an earlier descriptor: i32 its number
    FILE_HOST,       // a host file: u32 its handle's index, then the host's part
    FILE_TMPFS,      // a tmpfs file: its mount's name, u64 inode, i64 offset, u32 open flags
    FILE_UNIX,       // an AF_UNIX socket: u32 endpoint, u32 open flags
    FILE_TMPFS_DESCRIPTION, // a shared regular file: its mount's name, u32 index and u32 generation
    FILE_EVENT,       // a shared event description: u32 index, u32 generation
    FILE_SIGNALFD,    // u64 mask and u8 nonblock, reading the child's own signals
    FILE_FIFO,        // a shared FIFO endpoint: u32 index, u32 generation
    FILE_SOCKET,      // a native socket: u32 packet index, then the guest socket state
    FILE_STATUS,      // a shared file (KernelFileOps.share): u32 maker, u32 mount, u32 index, u32 generation, u64 identity
    FILE_PIDFD,       // a pidfd (core/task/pidfd.h): i32 pid, u64 identity, u32 flags
};

static int emit(void *context, const void *data, size_t size) {
    KernelHandoff *handoff = context;
    if (handoff->size + size > handoff->capacity) {
        size_t capacity = handoff->capacity ? handoff->capacity : 4096;
        while (capacity < handoff->size + size) capacity *= 2;
        unsigned char *grown = realloc(handoff->data, capacity);
        if (!grown) return -LINUX_ENOMEM;
        handoff->data = grown;
        handoff->capacity = capacity;
    }
    memcpy(handoff->data + handoff->size, data, size);
    handoff->size += size;
    return 0;
}

void kernel_handoff_init(KernelHandoff *handoff, const KernelHandoffFiles *host) {
    *handoff = (KernelHandoff){.host = host};
    snapshot_writer_init(&handoff->writer, emit, handoff);
}

int kernel_handoff_finish(KernelHandoff *handoff) { return snapshot_writer_finish(&handoff->writer); }

void kernel_handoff_release(KernelHandoff *handoff) {
    for (size_t index = 0; handoff->host && handoff->host->drop && index < handoff->handle_count; ++index)
        handoff->host->drop(handoff->handles[index]);
    snapshot_writer_release(&handoff->writer);
    free(handoff->handles);
    free(handoff->sockets);
    free(handoff->data);
    *handoff = (KernelHandoff){0};
}

static int put_socket(KernelHandoff *handoff, const GuestFdResource *resource) {
    if (!handoff->host || !handoff->host->open_socket || !guest_socket_resource(*resource)) return 0;
    SnapshotWriter *out = &handoff->writer;
    size_t mark = out->used;
    snapshot_put_u32(out, FILE_SOCKET);
    snapshot_put_u32(out, (uint32_t)handoff->socket_count);
    uintptr_t handle;
    int result = guest_socket_handoff_put(resource, out, &handle);
    if (result <= 0) {
        out->used = mark;
        return result;
    }
    if (handoff->socket_count == handoff->socket_capacity) {
        size_t capacity = handoff->socket_capacity ? handoff->socket_capacity * 2 : 8;
        uintptr_t *grown = realloc(handoff->sockets, capacity * sizeof(*grown));
        if (!grown) return -LINUX_ENOMEM;
        handoff->sockets = grown;
        handoff->socket_capacity = capacity;
    }
    handoff->sockets[handoff->socket_count++] = handle;
    return result;
}

// Writes how the new worker opens `resource` again. 1; 0 when it cannot, with nothing written;
// or a negative errno.
static int put_file(KernelHandoff *handoff, const KernelFiles *files, const GuestFdResource *resource,
                    int share_description) {
    SnapshotWriter *out = &handoff->writer;
    char mount[KERNEL_TMPFS_MOUNT_NAME];
    uint64_t ino;
    int64_t offset;
    unsigned open_flags;
    uint32_t ref;
    if (share_description) {
        int socket = put_socket(handoff, resource);
        if (socket) return socket;
        KernelSharedFile shared;
        int status = kernel_shared_file_of(files, resource, 1, &shared);
        if (status < 0) return status;
        if (status) {
            snapshot_put_u32(out, FILE_STATUS);
            snapshot_put_u32(out, shared.maker);
            snapshot_put_u32(out, shared.mount);
            snapshot_put_u32(out, shared.id.index);
            snapshot_put_u32(out, shared.id.generation);
            snapshot_put_u64(out, shared.identity);
            return 1;
        }
        if (kernel_signalfd_is_resource(*resource)) { // a process outside an instance
            snapshot_put_u32(out, FILE_SIGNALFD);
            return kernel_signalfd_handoff_put(resource, out);
        }
        KernelObjectId id;
        if (kernel_event_file_id(resource, &id)) {
            snapshot_put_u32(out, FILE_EVENT);
            snapshot_put_u32(out, id.index);
            snapshot_put_u32(out, id.generation);
            return 1;
        }
        if (kernel_shared_fifo_file_id(resource, &id)) {
            snapshot_put_u32(out, FILE_FIFO);
            snapshot_put_u32(out, id.index);
            snapshot_put_u32(out, id.generation);
            return 1;
        }
        int result = kernel_tmpfs_share_file(resource, mount, sizeof(mount), &id);
        if (result < 0) return result;
        if (result) {
            snapshot_put_u32(out, FILE_TMPFS_DESCRIPTION);
            snapshot_put_string(out, mount);
            snapshot_put_u32(out, id.index);
            snapshot_put_u32(out, id.generation);
            return result;
        }
    }
    if (kernel_pidfd_is_resource(resource)) {
        snapshot_put_u32(out, FILE_PIDFD);
        return kernel_pidfd_handoff_put(resource, out);
    }
    if (!kernel_tmpfs_file_identity(resource, mount, sizeof(mount), &ino, &offset, &open_flags)) {
        snapshot_put_u32(out, FILE_TMPFS);
        snapshot_put_string(out, mount);
        snapshot_put_u64(out, ino);
        snapshot_put_u64(out, (uint64_t)offset);
        snapshot_put_u32(out, open_flags);
        return 1;
    }
    if (kernel_unix_file(resource, &ref, &open_flags)) {
        snapshot_put_u32(out, FILE_UNIX);
        snapshot_put_u32(out, ref);
        snapshot_put_u32(out, open_flags);
        return 1;
    }
    const KernelHandoffFiles *host = handoff->host;
    if (!host || (host->handle_limit && handoff->handle_count == host->handle_limit)) return 0;
    if (handoff->handle_count == handoff->handle_capacity) {
        size_t capacity = handoff->handle_capacity ? 2 * handoff->handle_capacity : 8;
        int64_t *grown = realloc(handoff->handles, capacity * sizeof(*grown));
        if (!grown) return -LINUX_ENOMEM;
        handoff->handles = grown;
        handoff->handle_capacity = capacity;
    }
    // The host's part follows its kind; a file that is not the host's takes both back.
    size_t mark = out->used;
    snapshot_put_u32(out, FILE_HOST);
    snapshot_put_u32(out, (uint32_t)handoff->handle_count);
    int put = host->put(files, resource, share_description, &handoff->handles[handoff->handle_count], out);
    if (put > 0) ++handoff->handle_count;
    else out->used = mark;
    return put;
}

int kernel_handoff_put_files(KernelHandoff *handoff, const KernelFiles *files, unsigned how) {
    const GuestFdTable *table = files->table;
    SnapshotWriter *out = &handoff->writer;
    // The namespace comes first: the new worker attaches its mounts before it adopts a descriptor of
    // one (by its key, kernel_files_mount_key).
    uint32_t inode, index = kernel_mount_space_index(files, &inode);
    snapshot_begin(out, HANDOFF_MOUNTS, 0);
    snapshot_put_u32(out, index);
    snapshot_put_u32(out, inode);
    snapshot_end(out);
    // The descriptors written, by open file description, for those that share one.
    struct Written {
        const GuestFileDescription *file;
        int fd;
    } *written = NULL;
    size_t count = 0, capacity = 0;
    int error = 0;
    for (int fd = guest_fd_next(table, 0); !error && fd >= 0; fd = guest_fd_next(table, fd + 1)) {
        const GuestFileDescription *file = guest_fd_file(table, fd);
        if (!file) continue;
        int flags = guest_fd_get_flags(table, fd);
        if ((how & KERNEL_HANDOFF_EXEC) && (flags & GUEST_FD_CLOEXEC)) continue;
        snapshot_begin(out, HANDOFF_DESCRIPTOR, 0);
        snapshot_put_u32(out, (uint32_t)fd);
        snapshot_put_u32(out, (uint32_t)flags | (guest_file_resource(file)->read_only ? DESCRIPTOR_READ_ONLY : 0));
        size_t index = 0;
        while (index < count && written[index].file != file) ++index;
        if (index < count) {
            snapshot_put_u32(out, FILE_SHARED);
            snapshot_put_u32(out, (uint32_t)written[index].fd);
            snapshot_end(out);
            continue;
        }
        int put = put_file(handoff, files, guest_file_resource(file), 1);
        if (put <= 0) {
            snapshot_cancel(out);
            if (!put && (how & KERNEL_HANDOFF_EVERY)) error = -LINUX_ENOTSUP;
            else error = put;
            continue;
        }
        snapshot_end(out);
        if (count == capacity) {
            capacity = capacity ? 2 * capacity : 8;
            struct Written *grown = realloc(written, capacity * sizeof(*grown));
            if (!grown) {
                error = -LINUX_ENOMEM;
                continue;
            }
            written = grown;
        }
        written[count++] = (struct Written){file, fd};
    }
    free(written);
    return error ? error : out->error;
}

// The open file put_file wrote, or how it shares an earlier descriptor's (*shared).
static int get_file(SnapshotReader *in, KernelFiles *files, KernelProcess *process, const KernelHandoffFiles *host,
                    const int64_t *handles, size_t count, GuestFdResource *out, int *shared) {
    *shared = -1;
    Instance *instance = process ? process->instance : NULL;
    switch (snapshot_get_u32(in)) {
    case FILE_SHARED:
        *shared = (int)snapshot_get_u32(in);
        return in->error;
    case FILE_SOCKET: {
        uint32_t index = snapshot_get_u32(in);
        if (in->error || !host || !host->open_socket || !host->guest_sockets) return -LINUX_EINVAL;
        uintptr_t socket;
        int error = host->open_socket(host->socket_packets, host->socket_packets_size, index, &socket);
        return error ? error : guest_socket_handoff_get(host->guest_sockets, instance, socket, in, out);
    }
    case FILE_HOST: {
        uint32_t index = snapshot_get_u32(in);
        if (in->error || !host || index >= count) return -LINUX_EINVAL;
        return host->get(files, instance, handles[index], in, out);
    }
    case FILE_TMPFS: {
        char name[KERNEL_TMPFS_MOUNT_NAME];
        snapshot_get_string(in, name, sizeof(name));
        uint64_t ino = snapshot_get_u64(in);
        int64_t offset = (int64_t)snapshot_get_u64(in);
        unsigned open_flags = snapshot_get_u32(in);
        KernelTmpFs *fs = in->error ? NULL : kernel_snapshot_tmpfs_named(files, name);
        return fs ? kernel_tmpfs_open_node(fs, ino, open_flags, offset, out) : -LINUX_ENOENT;
    }
    case FILE_TMPFS_DESCRIPTION: {
        char name[KERNEL_TMPFS_MOUNT_NAME];
        snapshot_get_string(in, name, sizeof(name));
        KernelObjectId id = {0};
        id.index = snapshot_get_u32(in);
        id.generation = snapshot_get_u32(in);
        if (in->error) return in->error;
        KernelTmpFs *fs = kernel_snapshot_tmpfs_named(files, name);
        return fs ? kernel_tmpfs_adopt_file(fs, id, out) : kernel_tmpfs_adopt_description(instance, id, name, out);
    }
    case FILE_UNIX: {
        uint32_t ref = snapshot_get_u32(in);
        unsigned open_flags = snapshot_get_u32(in);
        if (in->error || !instance) return -LINUX_EINVAL;
        return kernel_unix_file_adopt(instance->unix_sockets, ref, open_flags, out);
    }
    case FILE_SIGNALFD:
        return process ? kernel_signalfd_handoff_get(process, in, out) : -LINUX_EINVAL;
    case FILE_PIDFD:
        return kernel_pidfd_handoff_get(instance, in, out);
    case FILE_STATUS: {
        KernelSharedFile shared;
        shared.maker = snapshot_get_u32(in);
        shared.mount = snapshot_get_u32(in);
        shared.id.index = snapshot_get_u32(in);
        shared.id.generation = snapshot_get_u32(in);
        shared.identity = snapshot_get_u64(in);
        return in->error ? in->error : kernel_shared_file_adopt(files, process, &shared, out);
    }
    case FILE_EVENT: {
        KernelObjectId id;
        id.index = snapshot_get_u32(in);
        id.generation = snapshot_get_u32(in);
        return in->error ? in->error : kernel_event_file_adopt(instance, files->table->epolls, id, out);
    }
    case FILE_FIFO: {
        KernelObjectId id;
        id.index = snapshot_get_u32(in);
        id.generation = snapshot_get_u32(in);
        return in->error ? in->error : kernel_shared_fifo_adopt(instance, id, out);
    }
    default: return -LINUX_EINVAL;
    }
}

// The mount namespace the stream's process is in: this worker joins it and attaches its mounts.
// The process's record says so again (KernelPidRecord.mount_ns_inode): the worker published the
// namespace its files were in when it took its pid, before it joined this one, and what holds a
// namespace (kernel_mount_space_process_gone) and /proc/PID/ns/mnt read the record.
static int get_mounts(SnapshotReader *in, KernelFiles *files, KernelProcess *process) {
    uint32_t index = snapshot_get_u32(in), inode = snapshot_get_u32(in);
    if (in->error) return in->error;
    if (!process || !process->instance) return 0;
    int error = kernel_mount_space_join(files, process->instance, index, inode);
    KernelProcessTable *table = kernel_process_table(process);
    if (!error && table && process->pid > 0)
        kernel_ptable_set_mountns(table, process->pid, kernel_mount_space_inode(files));
    return error;
}

static int get_descriptor(SnapshotReader *in, KernelFiles *files, KernelProcess *process, const KernelHandoffFiles *host,
                          const int64_t *handles, size_t count) {
    int fd = (int)snapshot_get_u32(in);
    unsigned flags = snapshot_get_u32(in);
    GuestFdResource resource;
    int shared;
    int error = in->error ? in->error : get_file(in, files, process, host, handles, count, &resource, &shared);
    if (error) return error;
    resource.read_only = (flags & DESCRIPTOR_READ_ONLY) != 0;
    flags &= ~DESCRIPTOR_READ_ONLY;
    if (shared >= 0) return guest_fd_dup_exact(files->table, shared, fd, flags) < 0 ? -LINUX_EMFILE : 0;
    return guest_fd_install(files->table, fd, resource, flags) < 0 ? -LINUX_EMFILE : 0;
}

// The new worker's mounts are what it started with; a file the stream names by its mount (a tmpfs
// the guest mounted since) is found only once they are the instance's (kernel_files_sync).
static void mounts_current(KernelFiles *files, const KernelProcess *process) {
    if (process && process->instance) kernel_files_sync(files, process->instance);
}

int kernel_handoff_get_files(const void *data, size_t size, KernelFiles *files, KernelProcess *process,
                             const KernelHandoffFiles *host, const int64_t *handles, size_t count) {
    SnapshotReader reader, section;
    uint32_t type, flags;
    mounts_current(files, process);
    int error = snapshot_reader_init(&reader, data, size), more;
    while (!error && (more = snapshot_next(&reader, &type, &flags, &section)) > 0)
        if (type == HANDOFF_DESCRIPTOR) error = get_descriptor(&section, files, process, host, handles, count);
        else if (type == HANDOFF_MOUNTS) error = get_mounts(&section, files, process);
    return error ? error : more < 0 ? more : 0;
}

// ---- The exec record ----------------------------------------------------------------------------

// What the new worker checks the program's file is: the one the parent prepared.
static void put_identity(SnapshotWriter *out, const KernelStat *status) {
    snapshot_put_u64(out, status->dev);
    snapshot_put_u64(out, status->ino);
    snapshot_put_u64(out, (uint64_t)status->size);
    snapshot_put_u64(out, (uint64_t)status->mtime.sec);
    snapshot_put_u64(out, (uint64_t)status->mtime.nsec);
    snapshot_put_u64(out, (uint64_t)status->ctime.sec);
    snapshot_put_u64(out, (uint64_t)status->ctime.nsec);
}

static void put_strings(SnapshotWriter *out, size_t count, char *const *strings) {
    snapshot_put_u32(out, (uint32_t)count);
    for (size_t index = 0; index < count; ++index) snapshot_put_string(out, strings[index]);
}

// The program section: what execve was given and the file it runs, open when it can travel so
// (no path need name it: /proc/self/exe, a file since unlinked). -LINUX_ENOTSUP for a file that
// cannot, and that the new worker could not tell is the same.
static int put_program(KernelHandoff *handoff, const KernelFiles *files, const KernelExec *exec) {
    SnapshotWriter *out = &handoff->writer;
    if (!exec->file) return -LINUX_ENOTSUP;
    snapshot_begin(out, HANDOFF_PROGRAM, 0);
    snapshot_put_string(out, exec->path);
    snapshot_put_string(out, exec->program);
    put_strings(out, exec->argc, exec->argv);
    put_strings(out, exec->envc, exec->envp);
    size_t mark = out->used;
    snapshot_put_u32(out, PROGRAM_OPEN | (guest_file_resource(exec->file)->read_only ? DESCRIPTOR_READ_ONLY : 0));
    int put = put_file(handoff, files, guest_file_resource(exec->file), 0);
    if (!put) {
        KernelStat status;
        if (kernel_file_stat(exec->file, &status)) {
            snapshot_cancel(out);
            return -LINUX_ENOTSUP;
        }
        out->used = mark;
        snapshot_put_u32(out, PROGRAM_NAMED);
        put_identity(out, &status);
    }
    if (put < 0) {
        snapshot_cancel(out);
        return put;
    }
    snapshot_end(out);
    return out->error;
}

static void put_process(SnapshotWriter *out, const KernelTask *task, const KernelFiles *files) {
    const KernelProcess *process = task->process;
    snapshot_begin(out, HANDOFF_PROCESS, 0);
    snapshot_put_u32(out, (uint32_t)process->pid);
    snapshot_put_u32(out, (uint32_t)task->secure_exec);
    snapshot_put_u64(out, task->signal_mask);
    snapshot_put_u32(out, files->fs->umask);
    snapshot_put_string(out, files->fs->cwd.path);
    for (int signal = 0; signal < 64; ++signal) {
        const LinuxSigAction *action = kernel_signal_action(process, signal + 1);
        snapshot_put_u64(out, action->handler);
        snapshot_put_u64(out, action->flags);
        snapshot_put_u64(out, action->restorer);
        snapshot_put_u64(out, action->mask);
    }
    // ITIMER_REAL, which execve keeps (core/task/timer.h).
    KernelItimerState real;
    kernel_timers_export_real(task->process, &real);
    snapshot_put_u64(out, (uint64_t)real.value);
    snapshot_put_u64(out, (uint64_t)real.interval);
    snapshot_end(out);
}

// A start the host may go on with (HostProc.start_exec): the record it reads meanwhile, and its
// answer. Held by the call, while the park keeps it (kernel_park_keep), and by the host from the
// ask until kernel_exec_started: the last to let go frees it.
struct KernelExecStart {
    _Atomic uint32_t done;
    int64_t result;
    _Atomic uint32_t holders;
    KernelProcess *process; // the call's, to wake; NULL once the call let go
    KernelHandoff record;
};

static const char start_tag;

// Lets go of one hold; whether that was the last, and the start is gone.
static int start_put(KernelExecStart *start) {
    if (atomic_fetch_sub_explicit(&start->holders, 1u, memory_order_acq_rel) != 1) return 0;
    kernel_handoff_release(&start->record);
    free(start);
    return 1;
}

// The park lets go of the call's hold: the thread ends with the start going on.
static void start_let_go(void *object) {
    KernelExecStart *start = object;
    start->process = NULL;
    start_put(start);
}

void kernel_exec_started(KernelExecStart *start, int64_t result) {
    start->result = result;
    atomic_store_explicit(&start->done, 1u, memory_order_release);
    if (start->process) kernel_signal_events_changed(start->process);
    start_put(start);
}

// The host has answered `started` (`asked`; otherwise `started` is why it was not asked): the
// rest of kernel_exec_record_start, as it says. The record is let go of by the caller.
static int64_t exec_started(KernelTask *task, int asked, int64_t started) {
    KernelProcess *process = task->process;
    KernelVforkChild *child = kernel_vfork_child(process);
    int32_t pid = process->pid;
    if (started > 0) {
        kernel_files_after_fork(&child->kernel_files, 0);
    } else if (asked) {
        kernel_files_fork_prepare(&child->kernel_files, pid, 1);
    }
    if (started <= 0) {
        kernel_vfork_exit(task, KERNEL_SIGSEGV);
        return 0;
    }
    // What is pending for the child goes to the new worker, the pid's host now, as Linux keeps it
    // across execve: the thread's for the thread, which is the process's first now, the process's
    // for the process. The table holds them until the new worker takes them as it starts.
    KernelProcessTable *table = kernel_process_table(process);
    LinuxSignalfdSiginfo info;
    while (kernel_signal_queue_take(&task->pending, ~UINT64_C(0), &info))
        kernel_ptable_queue_signal(table, pid, pid, &info);
    while (kernel_signal_queue_take(&process->shared_pending, ~UINT64_C(0), &info))
        kernel_ptable_queue_signal(table, pid, 0, &info);
    return started;
}

// The start the park keeps, which the host goes on with: KERNEL_PARK until it is over (the park
// has it again then), or what the execve returns.
static int64_t wait_started(KernelTask *task, KernelExecStart *start) {
    KernelProcess *process = task->process;
    uint32_t seen = atomic_load_explicit(&process->signal_events, memory_order_acquire);
    if (!atomic_load_explicit(&start->done, memory_order_acquire))
        return kernel_park_hold_word_uninterruptible(task, kernel_signal_word_wait, process, &process->signal_events,
                                                     seen, -1);
    kernel_park_reclaim(task, &start_tag);
    int64_t started = exec_started(task, 1, start->result);
    start->process = NULL;
    start_put(start);
    return started;
}

int kernel_exec_record_pending(KernelTask *task, int64_t *started) {
    KernelPark *park = &task->park;
    for (size_t index = 0; index < park->kept_count; ++index) {
        if (park->kept[index].tag != &start_tag) continue;
        *started = wait_started(task, park->kept[index].object);
        return 1;
    }
    return 0;
}

int64_t kernel_exec_record_start(KernelTask *task, const KernelProgram *program, const KernelHandoffFiles *host,
                                 unsigned how) {
    KernelProcess *process = task->process;
    KernelVforkChild *child = kernel_vfork_child(process);
    const HostProc *proc = process->host ? process->host->proc : NULL;
    if (!child || !proc || !proc->start_exec || kernel_seccomp_mode(task)) return -LINUX_ENOTSUP;
    const KernelFsContext *context = child->kernel_files.fs;
    if (context->refs > 1 || context->root.mount || context->root_unavailable) return -LINUX_ENOTSUP;
    // Where the call may park, the record is a start's, which the park keeps from now on, so that
    // the host may go on with it (struct KernelExecStart). Without memory the host answers at once.
    KernelExecStart *start = kernel_park_may(task) ? calloc(1, sizeof(*start)) : NULL;
    if (start) {
        atomic_init(&start->holders, 1u);
        start->process = process;
        kernel_handoff_init(&start->record, host);
        if (kernel_park_keep(task, start, start_let_go, &start_tag)) start = NULL; // freed
    }
    KernelHandoff local;
    KernelHandoff *record = start ? &start->record : &local;
    if (!start) kernel_handoff_init(record, host);
    GuestFdTable *shared;
    // What can fail without the host comes first: until the point of no return, the host may still
    // carry out the execve its own way. Without memory for its own table, execve is ENOMEM, as
    // Linux's unshare_files makes it.
    int error = kernel_vfork_unshare_files(child, &shared);
    if (!error) error = kernel_handoff_put_files(record, &child->kernel_files, how | KERNEL_HANDOFF_EXEC);
    if (!error) error = put_program(record, &child->kernel_files, &program->exec);
    if (error) {
        if (start) start = kernel_park_reclaim(task, &start_tag);
        kernel_vfork_rejoin_files(child, shared);
        if (start) start_let_go(start);
        else kernel_handoff_release(record);
        return error;
    }
    kernel_process_exec(task, &program->exec);
    // The descriptors the child does not keep go now, so that it holds only those it inherits
    // (kernel_files_fork_prepare).
    guest_fd_close_on_exec(&child->files);
    put_process(&record->writer, task, &child->kernel_files);
    int32_t pid = process->pid;
    error = kernel_handoff_finish(record);
    if (!error) error = kernel_files_fork_prepare(&child->kernel_files, pid, 0);
    if (error) {
        if (start) kernel_park_reclaim(task, &start_tag);
        int64_t started = exec_started(task, 0, error);
        if (start) start_let_go(start);
        else kernel_handoff_release(record);
        return started;
    }
    if (start) atomic_fetch_add_explicit(&start->holders, 1u, memory_order_relaxed); // the host's
    int64_t started = proc->start_exec(task, pid, record, start);
    if (start && started == -LINUX_EINPROGRESS) return wait_started(task, start);
    if (start) {
        kernel_park_reclaim(task, &start_tag);
        int gone = start_put(start); // the host's: it answered, and the call's hold is still there
        assert(!gone);
        (void)gone;
    }
    started = exec_started(task, 1, started);
    if (start) start_let_go(start);
    else kernel_handoff_release(record);
    return started;
}

static int get_identity(SnapshotReader *in, GuestFileDescription *file) {
    KernelStat status;
    uint64_t want[7], have[7];
    for (size_t index = 0; index < 7; ++index) want[index] = snapshot_get_u64(in);
    if (in->error || kernel_file_stat(file, &status)) return -LINUX_ENOEXEC;
    have[0] = status.dev, have[1] = status.ino, have[2] = (uint64_t)status.size;
    have[3] = (uint64_t)status.mtime.sec, have[4] = (uint64_t)status.mtime.nsec;
    have[5] = (uint64_t)status.ctime.sec, have[6] = (uint64_t)status.ctime.nsec;
    return memcmp(want, have, sizeof(want)) ? -LINUX_ETXTBSY : 0;
}

// argv or envp: NULL-terminated, each string malloc'ed (KernelExec).
static int get_strings(SnapshotReader *in, size_t *count, char ***strings) {
    *count = snapshot_get_u32(in);
    if (in->error || *count > in->size) return -LINUX_EINVAL;
    if (!(*strings = calloc(*count + 1, sizeof(**strings)))) return -LINUX_ENOMEM;
    for (size_t index = 0; index < *count; ++index) {
        uint32_t length = snapshot_get_u32(in);
        const char *text = snapshot_get_view(in, length);
        if (!text) return -LINUX_EINVAL;
        if (!((*strings)[index] = malloc((size_t)length + 1))) return -LINUX_ENOMEM;
        memcpy((*strings)[index], text, length);
        (*strings)[index][length] = 0;
    }
    return 0;
}

static int get_program(SnapshotReader *in, KernelFiles *files, KernelProcess *process, const KernelHandoffFiles *host,
                       const int64_t *handles, size_t count, KernelExec *exec) {
    snapshot_get_string(in, exec->path, sizeof(exec->path));
    snapshot_get_string(in, exec->program, sizeof(exec->program));
    int error = in->error ? in->error : get_strings(in, &exec->argc, &exec->argv);
    if (!error) error = get_strings(in, &exec->envc, &exec->envp);
    if (error) return error;
    uint32_t form = snapshot_get_u32(in);
    if (form == PROGRAM_NAMED) {
        error = in->error ? in->error : kernel_files_load(files, exec->program, &exec->contents, &exec->file);
        return error ? error : get_identity(in, exec->file);
    }
    GuestFdResource resource;
    int shared;
    if ((error = get_file(in, files, process, host, handles, count, &resource, &shared))) return error;
    resource.read_only = (form & DESCRIPTOR_READ_ONLY) != 0;
    if (shared >= 0 || !(exec->file = guest_file_create(files->table, resource))) return -LINUX_EINVAL;
    return kernel_file_load(exec->file, &exec->contents);
}

static int get_process(SnapshotReader *in, KernelTask *task, KernelFiles *files) {
    KernelProcess *process = task->process;
    char cwd[KERNEL_PATH_MAX];
    if ((int32_t)snapshot_get_u32(in) != process->pid) return -LINUX_EINVAL;
    task->secure_exec = (int)snapshot_get_u32(in);
    task->signal_mask = snapshot_get_u64(in) & ~KERNEL_SIGNAL_UNBLOCKABLE;
    files->fs->umask = snapshot_get_u32(in);
    snapshot_get_string(in, cwd, sizeof(cwd));
    for (int signal = 0; signal < 64; ++signal) {
        LinuxSigAction *action = &process->actions[signal];
        action->handler = snapshot_get_u64(in);
        action->flags = snapshot_get_u64(in);
        action->restorer = snapshot_get_u64(in);
        action->mask = snapshot_get_u64(in);
    }
    KernelItimerState real;
    real.value = (int64_t)snapshot_get_u64(in);
    real.interval = (int64_t)snapshot_get_u64(in);
    if (in->error) return in->error;
    // execve's own changes, and the host's dispositions after them.
    kernel_signal_on_exec(task);
    kernel_signal_route_all(process);
    kernel_timers_import_real(process, &real);
    return kernel_files_chdir(files, cwd);
}

int kernel_exec_record_adopt(const void *data, size_t size, KernelTask *task, KernelFiles *files,
                             const KernelHandoffFiles *host, const int64_t *handles, size_t count, KernelExec *exec) {
    SnapshotReader reader, section;
    uint32_t type, flags;
    mounts_current(files, task->process);
    int error = snapshot_reader_init(&reader, data, size), more = 0, process = 0, program = 0;
    while (!error && (more = snapshot_next(&reader, &type, &flags, &section)) > 0) {
        if (type == HANDOFF_DESCRIPTOR)
            error = get_descriptor(&section, files, task->process, host, handles, count);
        else if (type == HANDOFF_MOUNTS)
            error = get_mounts(&section, files, task->process);
        else if (type == HANDOFF_PROCESS && (process = 1))
            error = get_process(&section, task, files);
        else if (type == HANDOFF_PROGRAM && (program = 1))
            error = get_program(&section, files, task->process, host, handles, count, exec);
    }
    if (!error && more < 0) error = more;
    if (!error)
        files->table->posix_lock_pid = task->process->pid;
    // execve keeps the process's limits: its RLIMIT_NOFILE is its record's, not this worker's
    // first process's, which the table had until now.
    if (!error) kernel_process_sync_nofile(task->process, files->table);
    if (!error && program) kernel_task_name_after(task, exec); // the program the record's execve ran
    if (!error) kernel_ptrace_program_started(task);
    return error ? error : process && program ? 0 : -LINUX_EINVAL;
}

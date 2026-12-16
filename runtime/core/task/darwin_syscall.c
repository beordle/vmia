#include "core/snapshot/snapshot.h"
#include "core/task/darwin_syscall.h"
#include "abi/darwin/codesign.h"
#include "abi/darwin/iokit.h"
#include "abi/darwin/macho.h"
#include "abi/darwin/sandbox.h"
#include "core/audio/dsp.h"
#include "core/task/darwin_devices.h"
#include "core/task/darwin_surface.h"
#include "core/task/darwin_workqueue.h"
#include "core/linux_errno.h"
#include "core/event/waiter.h"
#include "core/event/futex.h"
#include "core/event/shared_pipe.h"
#include "core/fd/sys_file.h"
#include "core/fs/overlayfs.h"
#include "core/fs/dcache.h"
#include "core/fs/tmpfs.h"
#include "core/host_memory.h"
#include "core/snapshot/session_coord.h"
#include "core/instance/instance.h"
#include "core/instance/process_table.h"
#include "core/mm/mm.h"
#include "core/net/identity.h"
#include "core/net/unix_socket.h"
#include "core/task/clock.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_process.h"
#include "core/task/sys_signal.h"
#include "core/task/sys_task.h"
#include "core/task/task.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

// Darwin BSD syscall numbers and errors differ from the Linux ABI. This subset uses the same
// VMIA descriptors and task operations as Linux.
int darwin_abi_errno(int error) {
    switch (error) {
    case LINUX_EAGAIN: return 35;
    case LINUX_ENOSYS: return 78;
    case LINUX_EOPNOTSUPP: return 45;
    case LINUX_EOVERFLOW: return 84;
    case LINUX_ELOOP: return 62;
    case LINUX_EINPROGRESS: return 36;
    case LINUX_EALREADY: return 37;
    case LINUX_ENOTSOCK: return 38;
    case LINUX_ENAMETOOLONG: return 63;
    case LINUX_ESTALE: return 70;
    case LINUX_ETIMEDOUT: return 60;
    case LINUX_EOWNERDEAD: return 105;
    case LINUX_ENODATA: return 93; // ENOATTR
    default: return error > 0 && error <= LINUX_ERANGE ? error : 5;
    }
}

static const struct { uint64_t darwin, common; } darwin_file_flags[] = {
    {DARWIN_O_NONBLOCK, KOPEN_NONBLOCK}, {DARWIN_O_APPEND, KOPEN_APPEND},
    {DARWIN_O_NOCTTY, KOPEN_NOCTTY}, {DARWIN_O_CREAT, KOPEN_CREAT}, {DARWIN_O_TRUNC, KOPEN_TRUNC},
    {DARWIN_O_EXCL, KOPEN_EXCL}, {DARWIN_O_NOFOLLOW, KOPEN_NOFOLLOW},
    {DARWIN_O_DIRECTORY, KOPEN_DIRECTORY}, {DARWIN_O_CLOEXEC, KOPEN_CLOEXEC},
    {DARWIN_O_EVTONLY, KOPEN_PATH},
    {0x00000080u, 0}, {0x00400000u, 0}, // O_SYNC, O_DSYNC
    {0x00200000u, KOPEN_NOFOLLOW}, // O_SYMLINK
    {0x08000000u, 0}, // macOS 26 SQLite open flag (O_DP_GETRAWUNENCRYPTED / O_CLOFORK)
};

static int darwin_open_flags(uint64_t guest, uint64_t *common) {
    *common = guest & DARWIN_O_ACCMODE;
    guest &= ~(uint64_t)DARWIN_O_ACCMODE;
    for (size_t i = 0; i < sizeof(darwin_file_flags) / sizeof(darwin_file_flags[0]); ++i) {
        if (guest & darwin_file_flags[i].darwin) *common |= darwin_file_flags[i].common;
        guest &= ~darwin_file_flags[i].darwin;
    }
    return guest ? -LINUX_EINVAL : 0;
}

static int64_t darwin_open_fsevents(KernelTask *task, uint64_t open_flags) {
    if (!(task->process->files ? task->process->files->table : NULL) || !task->process->instance) return -LINUX_ENOENT;
    int fds[2] = {-1, -1};
    uint64_t pflags = (open_flags & DARWIN_O_CLOEXEC ? KOPEN_CLOEXEC : 0) |
                      (open_flags & DARWIN_O_NONBLOCK ? KOPEN_NONBLOCK : 0);
    int error = kernel_shared_pipe_create(task->process->instance, (task->process->files ? task->process->files->table : NULL), pflags, 0, 0, fds);
    if (error) return error;
    // Keep the write end referenced outside the guest FD table so read()/kevent() blocks
    // cleanly without EOF or busy-spinning (just like an idle /dev/fsevents stream).
    GuestFileDescription *wfile = guest_fd_file((task->process->files ? task->process->files->table : NULL), fds[1]);
    if (wfile) guest_file_retain(wfile);
    guest_fd_close((task->process->files ? task->process->files->table : NULL), fds[1]);
    return fds[0];
}

static int64_t darwin_open(KernelTask *task, GuestSyscall *call, uint64_t guard, unsigned guard_flags) {
    char fast_path[32];
    if (!guard && !guest_copy_string(task->process->memory, call->args[1], fast_path, sizeof(fast_path)) &&
        !strcmp(fast_path, "/dev/fsevents")) {
        return darwin_open_fsevents(task, call->args[2]);
    }
    enum { DARWIN_O_SHLOCK = 0x10, DARWIN_O_EXLOCK = 0x20, DARWIN_O_NONBLOCK = 0x04 };
    unsigned flags = 0;
    const uint64_t lock_flags = call->args[2] & (DARWIN_O_SHLOCK | DARWIN_O_EXLOCK);
    const int lock_nb = (call->args[2] & DARWIN_O_NONBLOCK) != 0;
    if (lock_flags) call->args[2] &= ~(uint64_t)(DARWIN_O_SHLOCK | DARWIN_O_EXLOCK);
    if (call->args[2] & DARWIN_O_NOFOLLOW_ANY) {
        flags = KERNEL_PATH_NO_SYMLINKS;
        call->args[2] &= ~(uint64_t)DARWIN_O_NOFOLLOW_ANY;
        if (call->args[2] & DARWIN_O_NOFOLLOW) return -LINUX_EINVAL;
    }
    if (call->args[2] & DARWIN_O_EXEC) {
        const uint64_t open_flags = call->args[2];
        if (!(open_flags & DARWIN_O_DIRECTORY)) return -LINUX_EOPNOTSUPP;
        if (open_flags & (DARWIN_O_ACCMODE | DARWIN_O_CREAT | DARWIN_O_TRUNC | DARWIN_O_EVTONLY))
            return -LINUX_EINVAL;
        flags |= KERNEL_OPEN_SEARCH;
        call->args[2] = (open_flags & ~DARWIN_O_EXEC) | DARWIN_O_EVTONLY;
    }
    int error = darwin_open_flags(call->args[2], &call->args[2]);
    if (error) return error;
    int64_t fd;
    if (guard || flags) {
        fd = guard ? kernel_files_openat_guarded(task->process->files, task->process->memory, call->args,
                                                 flags, guard, guard_flags)
                   : kernel_files_openat(task->process->files, task->process->memory, call->args, flags);
    } else {
        call->number = 56;
        fd = kernel_darwin_linux_syscall(task, call).value;
    }
    if (fd >= 0 && lock_flags) {
        uint64_t op = ((lock_flags & DARWIN_O_EXLOCK) ? 2u : 1u) | (lock_nb ? 4u : 0u);
        GuestSyscall flock_call = {.number = 32, .args = {(uint64_t)fd, op}};
        int64_t lerr = kernel_darwin_linux_syscall(task, &flock_call).value;
        if (lerr < 0) {
            GuestSyscall close_call = {.number = 57, .args = {(uint64_t)fd}};
            (void)kernel_darwin_linux_syscall(task, &close_call);
            return lerr;
        }
    }
    return fd;
}

static int64_t darwin_file_status(KernelTask *task, GuestSyscall *call) {
    call->number = 25;
    int64_t common = kernel_darwin_linux_syscall(task, call).value;
    if (common < 0) return common;
    uint64_t guest = (uint64_t)common & KOPEN_ACCMODE;
    for (size_t i = 0; i < sizeof(darwin_file_flags) / sizeof(darwin_file_flags[0]); ++i)
        if ((uint64_t)common & darwin_file_flags[i].common) guest |= darwin_file_flags[i].darwin;
    return (int64_t)(guest & ~DARWIN_O_CLOEXEC);
}

static int64_t darwin_ioctl(KernelTask *task, const GuestMemory *memory, const uint64_t args[8]) {
    // Only requests with matching argument layouts cross into the shared FD implementation.
    static const struct { uint32_t darwin, common; } commands[] = {
        {0x20006601, KERNEL_FIOCLEX}, {0x20006602, KERNEL_FIONCLEX},
        {0x4004667f, KERNEL_FIONREAD}, {0x8004667e, KERNEL_FIONBIO}, {0x8004667d, KERNEL_FIOASYNC},
        {0x40087468, KERNEL_TIOCGWINSZ}, {0x80087467, KERNEL_TIOCSWINSZ},
        {0x2000740d, KERNEL_TIOCEXCL}, {0x2000740e, KERNEL_TIOCNXCL},
    };
    if (!task->process->files) return -LINUX_ENOSYS;
    if (!guest_fd_get(task->process->files->table, (int)args[0])) return -LINUX_EBADF;
    switch ((uint32_t)args[1]) {
    case 0x80187301u: { // FSEVENTS_CLONE
        struct { uint64_t event_list; int32_t num_events; int32_t queue_depth; uint64_t fd_ptr; } req;
        if (guest_copy_in(memory, args[2], &req, sizeof(req))) return -LINUX_EFAULT;
        int64_t cfd = darwin_open_fsevents(task, DARWIN_O_CLOEXEC);
        if (cfd < 0) return cfd;
        int32_t out_fd = (int32_t)cfd;
        if (guest_copy_out(memory, req.fd_ptr, &out_fd, sizeof(out_fd))) {
            guest_fd_close((task->process->files ? task->process->files->table : NULL), out_fd);
            return -LINUX_EFAULT;
        }
        return 0;
    }
    case 0x80107364u: // FSEVENTS_DEVICE_FILTER
    case 0x20007365u: // FSEVENTS_WANT_COMPACT_EVENTS
    case 0x20007366u: // FSEVENTS_WANT_EXTENDED_INFO
    case 0x80047368u: // FSEVENTS_UNMOUNT_PENDING_ACK
        return 0;
    case 0x40087367u: { // FSEVENTS_GET_CURRENT_ID
        uint64_t id = 1;
        return guest_copy_out(memory, args[2], &id, sizeof(id)) ? -LINUX_EFAULT : 0;
    }
    case 0x40046501u: { // SIOCGKEVID (_IOR('e', 1, uint32_t))
        uint32_t id = 1;
        return guest_copy_out(memory, args[2], &id, sizeof(id)) ? -LINUX_EFAULT : 0;
    }
    case 0x800c6502u: { // SIOCSKEVFILT (_IOW('e', 2, struct kev_request))
        uint32_t req[3];
        return guest_copy_in(memory, args[2], req, sizeof(req)) ? -LINUX_EFAULT : 0;
    }
    case 0x400c6503u: { // SIOCGKEVFILT (_IOR('e', 3, struct kev_request))
        uint32_t req[3] = {0, 0, 0};
        return guest_copy_out(memory, args[2], req, sizeof(req)) ? -LINUX_EFAULT : 0;
    }
    default: break;
    }
    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); ++i) {
        if (args[1] == commands[i].darwin)
            return kernel_files_operation(task->process->files, memory, KFILE_IOCTL,
                                           (const uint64_t[6]){args[0], commands[i].common, args[2]});
    }
    return -LINUX_ENOTTY;
}

static int64_t darwin_fsctl(KernelTask *task, const DarwinHost *darwin,
                            const uint64_t args[8], int by_fd) {
    KernelFiles *files = task->process->files;
    if (!files || args[3]) return -LINUX_ENOSYS;
    KernelProcess *process = task->process;
    const GuestMemory *memory = process->memory;
    char path[DARWIN_PATH_MAX];
    if (by_fd) {
        const GuestFdResource *file = guest_fd_get(files->table, (int)args[0]);
        if (!file) return -LINUX_EBADF;
        int error = kernel_files_describe_file(files, file, path, sizeof(path));
        if (error) return -LINUX_EOPNOTSUPP;
    } else {
        int error = guest_copy_string(memory, args[0], path, sizeof(path));
        if (error) return error;
        KernelPath resolved;
        error = kernel_path_resolve(files, KERNEL_AT_FDCWD, path, KERNEL_PATH_FOLLOW, &resolved);
        if (error) return error;
        error = kernel_path_guest_name(&resolved, path, sizeof(path));
        kernel_path_release(&resolved);
        if (error) return error;
    }
    int access = kernel_ptable_darwin_sandbox_fsctl(kernel_cred_table(process), process->pid, (uint32_t)args[1]);
    if (access) return access > 0 ? -LINUX_EPERM : access;
    if (args[1] == DARWIN_FSCTL_APFS_GET_GRAFT_INFO) {
        struct { uint16_t count, flags; uint32_t reserved; uint64_t records; } info;
        if (guest_copy_in(memory, args[2], &info, sizeof(info))) return -LINUX_EFAULT;
        memset(&info, 0, sizeof(info));
        return guest_copy_out(memory, args[2], &info, sizeof(info));
    }
    if (args[1] != DARWIN_FSCTL_ROOT_DEVICE_STATUS || !darwin->root_device_status) return -LINUX_ENOSYS;
    if (strcmp(path, "/")) return -LINUX_EOPNOTSUPP;
    uint64_t status;
    int error = darwin->root_device_status(&status);
    return error ? error : guest_copy_out(memory, args[2], &status, sizeof(status));
}

static int64_t darwin_resource_limit(KernelTask *task, GuestSyscall *call, int set) {
    // Darwin accepts the POSIX variant in the resource number and orders the final limits differently.
    static const unsigned linux_resource[] = {0, 1, 2, 3, 4, 9, 8, 6, 7};
    unsigned resource = (uint32_t)call->args[0] & ~0x1000u;
    if (resource >= sizeof(linux_resource) / sizeof(linux_resource[0])) return -LINUX_EINVAL;
    call->args[0] = linux_resource[resource];
    call->number = set ? 164 : 163;
    int64_t result = kernel_darwin_linux_syscall(task, call).value;
    if (result || set) return result;
    const GuestMemory *memory = task->process->memory;
    uint64_t limits[2];
    int error = guest_copy_in(memory, call->args[1], limits, sizeof(limits));
    if (error) return error;
    for (size_t i = 0; i < 2; ++i)
        if (limits[i] > INT64_MAX) limits[i] = INT64_MAX; // Darwin RLIM_INFINITY
    return guest_copy_out(memory, call->args[1], limits, sizeof(limits));
}

static int64_t darwin_priority(KernelTask *task, const uint64_t args[6], int set) {
    unsigned scope = (uint32_t)args[0];
    uint32_t who = (uint32_t)args[1];
    if (scope > DARWIN_PRIORITY_USER || who > INT32_MAX) return -LINUX_EINVAL;
    const KernelCredentials *caller = kernel_task_cred(task);
    if (scope == DARWIN_PRIORITY_USER) {
        who = who ? kernel_cred_canonical_id(task, KERNEL_UID_MAP, who) : caller->euid;
        if (who == UINT32_MAX) return -LINUX_ESRCH;
    }
    int nice = (int32_t)args[2];
    int error = kernel_ptable_darwin_priority(kernel_cred_table(task->process), task->process->pid, caller,
                                            scope, who, set, &nice);
    if (error) return error;
    // A negative nice value is still a successful signed 32-bit result.
    return set ? 0 : (uint32_t)nice;
}

static int darwin_iopolicy(KernelTask *task, const uint64_t args[6]) {
    enum { IO_POLICY_GET = 1, IO_POLICY_SET, IO_POLICY_DISK = 0 };
    unsigned command = (uint32_t)args[0];
    if (command != IO_POLICY_GET && command != IO_POLICY_SET) return -LINUX_EINVAL;
    struct { int32_t scope, type, policy; } request;
    KernelProcess *process = task->process;
    if (guest_copy_in(process->memory, args[1], &request, sizeof(request))) return -LINUX_EFAULT;
    if (request.type != IO_POLICY_DISK) {
        if (request.type > 0 && request.type < 16 &&
            (request.scope == DARWIN_DISK_PROCESS || request.scope == DARWIN_DISK_THREAD)) {
            int error = kernel_ptable_darwin_vfs_policy(kernel_cred_table(process), process->pid, task->tid,
                                                        request.scope, request.type, command == IO_POLICY_SET,
                                                        &request.policy);
            if (error || command == IO_POLICY_SET) return error;
            return guest_copy_out(process->memory, args[1], &request, sizeof(request));
        }
        if (command == IO_POLICY_SET) return 0;
        request.policy = 0;
        return guest_copy_out(process->memory, args[1], &request, sizeof(request));
    }
    if (request.scope < DARWIN_DISK_PROCESS || request.scope > DARWIN_DISK_BACKGROUND) return -LINUX_EINVAL;
    int error = kernel_ptable_darwin_disk_policy(kernel_cred_table(process), process->pid, task->tid,
                                               request.scope, command == IO_POLICY_SET, &request.policy);
    if (error || command == IO_POLICY_SET) return error;
    return guest_copy_out(process->memory, args[1], &request, sizeof(request));
}

static int darwin_getpath(KernelTask *task, const GuestMemory *memory, const uint64_t args[6]) {
    KernelFiles *files = task->process->files;
    const GuestFdResource *file = guest_fd_get(files->table, (int)args[0]);
    if (!file) return -LINUX_EBADF;
    char path[DARWIN_PATH_MAX];
    int error = kernel_files_describe_file(files, file, path, sizeof(path));
    return error ? error : guest_copy_out(memory, args[2], path, strlen(path) + 1);
}

static uint32_t darwin_directory_flags(uint32_t flags) {
    return (flags & KERNEL_FILE_NOUNLINK ? DARWIN_SF_NOUNLINK : 0) |
           (flags & KERNEL_FILE_DATAVAULT ? DARWIN_UF_DATAVAULT : 0);
}

static int darwin_is_system_volume_path(const char *path) {
    return path && !strncmp(path, "/System/Volumes/", 16) && path[16] != '\0';
}

static int darwin_is_data_volume_path(const char *path) {
    return path && (!strcmp(path, "/System/Volumes/Data") || !strncmp(path, "/System/Volumes/Data/", 21));
}

static const char *darwin_apfs_device_name(const char *mounted_on, char out[32]) {
    if (!mounted_on || !strcmp(mounted_on, "/")) return "/dev/disk1s1";
    uint32_t h = 2166136261u;
    for (const char *s = mounted_on; *s; ++s) h = (h ^ (uint8_t)*s) * 16777619u;
    uint32_t slice = 2u + (h % 240u);
    static const char prefix[] = "/dev/disk1s";
    memcpy(out, prefix, sizeof(prefix) - 1);
    char *p = out + sizeof(prefix) - 1;
    if (slice >= 100u) *p++ = (char)('0' + slice / 100u);
    if (slice >= 10u) *p++ = (char)('0' + (slice / 10u) % 10u);
    *p++ = (char)('0' + slice % 10u);
    *p = '\0';
    return out;
}

static int32_t darwin_mount_fsid0(const KernelMount *mount, const char *mounted_on, const KernelStatfs *status,
                                  uint64_t dev) {
    if (mounted_on && !strcmp(mounted_on, "/System/Volumes/Data") && dev) return (int32_t)(dev ^ 1u);
    // Overlay statfs describes space on the writable layer. Its fsid need
    // not be the volume of the object (or even of the guest root).
    if (mount && mount->ops == &kernel_overlayfs_ops && dev) return (int32_t)dev;
    if (status && status->f_fsid[0]) return status->f_fsid[0];
    if (dev) return (int32_t)dev;
    uint32_t h = 2166136261u;
    const char *s = mounted_on ? mounted_on : "";
    for (; *s; ++s) h = (h ^ (uint8_t)*s) * 16777619u;
    return (int32_t)(256u + (h & 0x00ffffffu));
}

// Some generated resources have an owning filesystem but no printable path.
static const KernelMount *darwin_file_mount(const KernelFiles *files, const GuestFdResource *file) {
    const KernelFsContext *fs = files ? files->fs : NULL; // a process without descriptors has no mounts
    for (unsigned i = 0; fs && i < fs->mount_count; ++i) {
        const KernelMount *mount = &fs->mounts[i];
        if (mount->detached || (mount->bind_origin ? mount->mountinfo_id : 0) != file->bind_mount_id) continue;
        if (mount->ops->owns && mount->ops->owns(mount->fs, file)) return mount;
    }
    return NULL;
}

// Volume clients key both directories and files by their backing device.
static void darwin_volume_identity(KernelStat *st, const KernelMount *mount) {
    if (st->file_flags & KERNEL_FILE_BACKING_ID) {
        st->dev = st->backing_dev;
        st->ino = st->backing_ino;
    }
    // Generated filesystems can report dev=0. CarbonCore needs a distinct
    // device on every mount, identical to the first word of its fsid.
    if (!st->dev && mount) st->dev = (uint32_t)darwin_mount_fsid0(mount, mount->prefix, NULL, 0);
}

static int darwin_stat(KernelTask *task, const GuestMemory *memory, const uint64_t args[6], int64_t syscall) {
    KernelFiles *files = task->process->files;
    KernelStat st;
    const KernelMount *mount = NULL;
    int error;
    uint64_t output = args[1];
    if (syscall == 339) { // fstat64
        GuestFileDescription *file = guest_fd_acquire(files->table, (int)args[0]);
        if (!file) return -LINUX_EBADF;
        error = kernel_file_stat(file, &st);
        if (!error && kernel_tmpfs_is_darwin_shm(guest_file_resource(file))) {
            st = (KernelStat){.mode = st.mode & 07777, .uid = st.uid, .gid = st.gid, .size = st.size};
        }
        if (!error && !st.dev) mount = darwin_file_mount(files, guest_file_resource(file));
        guest_file_release(file);
    } else if (syscall == 469 || syscall == 470) { // fstatat, fstatat64
        enum {
            DARWIN_AT_REALDEV = 0x0200,
            DARWIN_AT_FDONLY = 0x0400,
            DARWIN_AT_RESOLVE_BENEATH = 0x2000,
            DARWIN_AT_UNIQUE = 0x8000,
        };
        uint64_t allowed = DARWIN_AT_SYMLINK_NOFOLLOW | DARWIN_AT_SYMLINK_NOFOLLOW_ANY |
                           DARWIN_AT_REALDEV | DARWIN_AT_FDONLY |
                           DARWIN_AT_RESOLVE_BENEATH | DARWIN_AT_UNIQUE;
        if (args[3] & ~allowed) return -LINUX_EINVAL;
        int dirfd = (int)args[0] == DARWIN_AT_FDCWD ? KERNEL_AT_FDCWD : (int)args[0];
        if (args[3] & DARWIN_AT_FDONLY) {
            GuestFileDescription *file = guest_fd_acquire(files->table, dirfd);
            if (!file) return -LINUX_EBADF;
            error = kernel_file_stat(file, &st);
            if (!error && !st.dev) mount = darwin_file_mount(files, guest_file_resource(file));
            guest_file_release(file);
        } else {
            unsigned flags = (args[3] & (DARWIN_AT_SYMLINK_NOFOLLOW | DARWIN_AT_SYMLINK_NOFOLLOW_ANY))
                             ? KERNEL_AT_SYMLINK_NOFOLLOW : 0;
            error = kernel_files_stat_at(files, memory, dirfd, args[1], flags, &st, &mount);
        }
        output = args[2];
    } else {
        unsigned flags = syscall == 340 ? KERNEL_AT_SYMLINK_NOFOLLOW : 0;
        error = kernel_files_stat_at(files, memory, KERNEL_AT_FDCWD, args[0], flags, &st, &mount);
    }
    if (error) return error;
    darwin_volume_identity(&st, mount);
    DarwinStat64 result = {
        .dev = (int32_t)st.dev, .ino = st.ino, .mode = (uint16_t)st.mode,
        .nlink = (uint16_t)st.nlink, .uid = st.uid, .gid = st.gid, .rdev = (int32_t)st.rdev,
        .size = st.size, .blksize = (int32_t)st.blksize, .blocks = st.blocks,
        .flags = darwin_directory_flags(st.file_flags),
        .atime = {st.atime.sec, st.atime.nsec}, .mtime = {st.mtime.sec, st.mtime.nsec},
        .ctime = {st.ctime.sec, st.ctime.nsec}, .birthtime = {st.btime.sec, st.btime.nsec},
    };
    return guest_copy_out(memory, output, &result, sizeof(result));
}

// The process table exposes DER entitlements only for verified platform code.
static int darwin_has_entitlement(KernelTask *task, const char *name) {
    KernelDarwinEntitlements *entitlements = malloc(sizeof(*entitlements));
    if (!entitlements) return 0;
    int result = kernel_ptable_darwin_signature(kernel_cred_table(task->process), task->process->pid,
                                                kernel_getpid(task), 0, NULL, entitlements, KERNEL_DARWIN_SIGNING_BLOBS);
    int enabled = !result && darwin_der_entitlement_enabled(entitlements->bytes, entitlements->size, name);
    free(entitlements);
    return enabled;
}

// A per-user data vault is a direct child of the user's Darwin data directory.
// Match the actual open directory, not the path the caller originally used.
static int darwin_user_vault(KernelTask *task, const char *path, const KernelStat *status, const char *label) {
    if (status->uid != kernel_task_cred(task)->euid || (status->file_flags & KERNEL_FILE_NOUNLINK))
        return 0;
    const DarwinVaultLabel *pending = &task->process->darwin.pending_vault;
    if (!label && pending->name[0] && pending->owner == status->uid) {
        if (pending->dev == status->dev && pending->ino == status->ino) {
            label = pending->name;
        } else if (pending->root_path[0] && darwin_sandbox_path_contains(pending->root_path, path)) {
            static const char prefix[] = "com.apple.rootless.storage.";
            char key[DARWIN_SANDBOX_STORAGE_KEY_SIZE];
            size_t len = strlen(pending->name);
            if (sizeof(prefix) - 1 + len >= sizeof(key)) return 0;
            memcpy(key, prefix, sizeof(prefix) - 1);
            memcpy(key + sizeof(prefix) - 1, pending->name, len + 1);
            return darwin_has_entitlement(task, key);
        }
    }
    char key[DARWIN_SANDBOX_STORAGE_KEY_SIZE];
    return darwin_sandbox_vault_key(path, label, key) && darwin_has_entitlement(task, key);
}

static int darwin_check_file_flags(void *context, const char *path, const char *mount_path, const KernelStat *status) {
    KernelTask *task = context;
    if (kernel_cred_guest_id(task, KERNEL_UID_MAP, kernel_task_cred(task)->euid) != 0 &&
        !darwin_user_vault(task, path, status, NULL)) return -LINUX_EPERM;
    const DarwinSandboxFile file = {.path = path, .mount_path = mount_path,
                                    .mode = status->mode ? status->mode : 0040000};
    int access = kernel_ptable_darwin_sandbox_file(kernel_cred_table(task->process), task->process->pid,
                                                  KERNEL_DARWIN_SANDBOX_FLAGS, &file);
    return access > 0 ? -LINUX_EPERM : access;
}

static int darwin_apply_file_flags(KernelTask *task, int dirfd, const char *path, uint32_t flags, int nofollow) {
    if (flags & ~(DARWIN_SF_NOUNLINK | DARWIN_UF_DATAVAULT)) return -LINUX_EOPNOTSUPP;
    int user = kernel_cred_guest_id(task, KERNEL_UID_MAP, kernel_task_cred(task)->euid) != 0;
    if (user && flags != DARWIN_UF_DATAVAULT) return -LINUX_EPERM;
    int access = kernel_ptable_darwin_sandbox_file(kernel_cred_table(task->process), task->process->pid,
                                                  KERNEL_DARWIN_SANDBOX_FLAGS, NULL);
    if (access < 0) return access;
    uint32_t kflags = (flags & DARWIN_SF_NOUNLINK ? KERNEL_FILE_NOUNLINK : 0) |
                      (flags & DARWIN_UF_DATAVAULT ? KERNEL_FILE_DATAVAULT : 0);
    return kernel_files_set_file_flags(task->process->files, dirfd, path, kflags, nofollow,
                                       (user || access) ? darwin_check_file_flags : NULL, task);
}

static int darwin_fchflags(KernelTask *task, int fd, uint32_t flags) {
    return darwin_apply_file_flags(task, fd, NULL, flags, 0);
}

// A host tree can contain more than one volume. Only walk parents for a
// device different from the mount root. Use guest paths, including whiteouts.
static int darwin_may_be_nested(const KernelMount *mount, uint64_t dev) {
    if (!mount || !dev || strcmp(mount->prefix, "/")) return 0;
    if (mount->ops == &kernel_overlayfs_ops) return kernel_overlayfs_root_device(mount->fs) != dev;
    return __atomic_load_n(&mount->has_root_id, __ATOMIC_ACQUIRE) != 1 || mount->root_id.dev != dev;
}

// Ask the overlay to identify a contiguous run of parents during one
// walk. Never reuse it for another statfs: either layer may have changed.
static int darwin_volume_parents(KernelFiles *files, const KernelMount *mount, char *path, size_t *length,
                                 uint64_t dev) {
    if (!mount->volume_tree || files->fs->root.mount || files->fs->root_unavailable ||
        mount->detached || mount->bind_origin || kernel_files_may_use(mount->ops)) return 0;
    char *slash = strrchr(path, '/');
    if (!slash || slash == path) return 0;
    *slash = 0;
    size_t parent = (size_t)(slash - path);
    size_t prefix = 0;
    uint64_t device = 0;
    KernelTask *task = kernel_current;
    int eligible = strchr(path + 1, '/') && kernel_files_find_mount(files, path, NULL) == mount &&
                   (!mount->fallback || !kernel_path_below(path, mount->fallback->prefix));
    // A single broker walk must not skip a guest container boundary.
    for (char *end = slash; eligible && task && task->process && end > path;) {
        char saved = *end;
        *end = 0;
        eligible = !kernel_ptable_darwin_container_access(kernel_cred_table(task->process), task->process->pid,
                                                          kernel_task_cred(task)->euid, path);
        *end = saved;
        do { --end; } while (*end != '/');
    }
    int ok = eligible && !mount->volume_tree(mount->fs, path + 1, &device, &prefix);
    *slash = '/';
    if (!ok || !prefix || prefix >= parent || path[1 + prefix] != '/') return 0;
    // The fd's own name need not still exist. Its parent on another
    // device means that the original name is already the volume root.
    if (device != dev) return 1;
    *length = 1 + prefix;
    path[*length] = 0;
    // A transition inside the probe is conclusive. Otherwise the
    // mount root itself must still be checked by the normal resolver.
    return strchr(path + 1, '/') != NULL;
}

static const char *darwin_volume_root(KernelFiles *files, const KernelMount *mount, const char *path,
                                      uint64_t dev, char storage[DARWIN_PATH_MAX]) {
    if (!mount) return "/";
    if (!strcmp(mount->prefix, "/") && darwin_is_data_volume_path(path)) return "/System/Volumes/Data";
    if (!path || path[0] != '/' || !path[1] || !darwin_may_be_nested(mount, dev)) return mount->prefix;
    size_t length = strnlen(path, DARWIN_PATH_MAX);
    if (length == DARWIN_PATH_MAX) return mount->prefix;
    memcpy(storage, path, length + 1);
    while (length > 1 && storage[length - 1] == '/') storage[--length] = 0;
    if (kernel_current && kernel_current->process)
        kernel_files_sync(files, kernel_current->process->instance);
    if (darwin_volume_parents(files, mount, storage, &length, dev)) return storage;
    while (length > 1) {
        char *slash = strrchr(storage, '/');
        size_t parent_len = slash == storage ? 1 : (size_t)(slash - storage);
        char saved = storage[parent_len];
        storage[parent_len] = 0;
        // Resolve each parent as a metadata query. On an overlay the broker
        // can walk both layers in one request. Rewalking each component and
        // then asking for its stat separately was quadratic in path depth.
        KernelPath parent;
        KernelStat st = {0};
        if (kernel_path_resolve_stat(files, KERNEL_AT_FDCWD, storage, KERNEL_PATH_FOLLOW, &parent, &st)) break;
        int error = 0;
        if (!st.mode)
            error = parent.mount->ops->stat ?
                parent.mount->ops->stat(parent.mount->fs, parent.node, parent.rest, 0, &st) : -LINUX_EOPNOTSUPP;
        if (!error) darwin_volume_identity(&st, parent.mount);
        kernel_path_release(&parent);
        if (error) break;
        if (st.dev != dev) {
            storage[parent_len] = saved;
            return storage;
        }
        length = parent_len;
    }
    return mount->prefix;
}

static uint32_t darwin_mount_type(const KernelMount *mount, const char *mounted_on) {
    if ((mount && (mount->ops == &kernel_overlayfs_ops || !strcmp(mount->prefix, "/"))) ||
        (mounted_on && !strcmp(mounted_on, "/"))) return 22u;
    return mounted_on && !strcmp(mounted_on, "/dev") ? 19u : 20u;
}

// KernelStatfs follows statvfs. Darwin counts blocks in allocation units
// (f_frsize) and reports the preferred transfer size separately as f_iosize.
static uint32_t darwin_allocation_size(const KernelStatfs *fs) {
    if (fs->f_frsize > 0) return (uint32_t)fs->f_frsize;
    return fs->f_bsize > 0 ? (uint32_t)fs->f_bsize : 4096u;
}

static int darwin_put_statfs(const GuestMemory *memory, uint64_t output, const KernelMount *mount,
                             const char *mounted_on, const KernelStatfs *status, uint64_t dev) {
    enum { MNT_RDONLY = 1, MNT_LOCAL = 0x1000, MNT_ROOTFS = 0x4000, MNT_DOVOLFS = 0x8000, MNT_DONTBROWSE = 0x100000 };
    const int is_root = mounted_on && !strcmp(mounted_on, "/");
    const uint32_t ftype = darwin_mount_type(mount, mounted_on);
    const int is_apfs = ftype == 22u;
    const int is_devfs = ftype == 19u;
    const int32_t fsid0 = darwin_mount_fsid0(mount, mounted_on, status, dev);
    const int32_t fsid1 = status->f_fsid[1] ? status->f_fsid[1] : (int32_t)ftype;
    DarwinStatfs64 result = {
        .block_size = darwin_allocation_size(status),
        .io_size = status->f_bsize > 0 ? (int32_t)status->f_bsize : (int32_t)darwin_allocation_size(status),
        .blocks = status->f_blocks, .blocks_free = status->f_bfree, .blocks_available = status->f_bavail,
        .files = status->f_files, .files_free = status->f_ffree, .fsid = {fsid0, fsid1},
        .type = ftype,
        .flags = MNT_LOCAL | (is_apfs ? MNT_DOVOLFS : MNT_DONTBROWSE),
    };
    if (mount && (mount->flags & KERNEL_MOUNT_READ_ONLY)) result.flags |= MNT_RDONLY;
    if (is_root) result.flags |= MNT_ROOTFS;
    if (darwin_is_system_volume_path(mounted_on)) result.flags |= MNT_DONTBROWSE;
    const char *tname = is_apfs ? "apfs" : (is_devfs ? "devfs" : "vmia");
    strcpy(result.type_name, tname);
    if (mounted_on) strcpy(result.mounted_on, mounted_on);
    char dev_buf[32];
    if (mount) strcpy(result.mounted_from, is_apfs ? darwin_apfs_device_name(mounted_on, dev_buf) : tname);
    return guest_copy_out(memory, output, &result, sizeof(result));
}

static int darwin_statfs(KernelTask *task, const GuestMemory *memory, uint64_t name, uint64_t output) {
    char pathname[DARWIN_PATH_MAX];
    int error = guest_copy_string(memory, name, pathname, sizeof(pathname));
    if (error) return error;
    if (!*pathname) return -LINUX_ENOENT;
    KernelPath path;
    KernelStat st = {0};
    error = kernel_path_resolve_stat(task->process->files, KERNEL_AT_FDCWD, pathname,
                                     KERNEL_PATH_FOLLOW, &path, &st);
    if (error) return error;
    const KernelMount *mount = path.mount;
    KernelStatfs status = {0};
    // A successful overlay probe already checked the path in this call.
    // Keep the normal existence check for misses and inconclusive probes.
    if (st.mode && mount->ops == &kernel_overlayfs_ops) {
        error = kernel_overlayfs_statfs_known(mount->fs, &status);
    } else {
        if (!st.mode && mount->ops->stat) (void)mount->ops->stat(mount->fs, path.node, path.rest, 0, &st);
        error = mount->ops->statfs ? mount->ops->statfs(mount->fs, path.node, path.rest, &status) : -LINUX_EOPNOTSUPP;
    }
    darwin_volume_identity(&st, mount);
    if (!error) {
        char storage[DARWIN_PATH_MAX];
        const char *on = mount->prefix;
        if ((darwin_may_be_nested(mount, st.dev) || (!strcmp(mount->prefix, "/") && darwin_is_data_volume_path(pathname))) &&
            !kernel_path_guest_name(&path, pathname, sizeof(pathname)))
            on = darwin_volume_root(task->process->files, mount, pathname, st.dev, storage);
        error = darwin_put_statfs(memory, output, mount, on, &status, st.dev);
    }
    kernel_path_release(&path);
    return error;
}

static int darwin_fstatfs(KernelTask *task, const GuestMemory *memory, int fd, uint64_t output) {
    KernelFiles *files = task->process->files;
    GuestFileDescription *file = guest_fd_acquire(files->table, fd);
    if (!file) return -LINUX_EBADF;
    const GuestFdResource *resource = guest_file_resource(file);
    KernelStatfs status = {.f_bsize = 4096, .f_frsize = 4096};
    KernelStat st = {0};
    if (resource->ops && resource->ops->stat) (void)resource->ops->stat(resource->metadata, &st);
    int error = resource->ops && resource->ops->statfs ? resource->ops->statfs(resource->metadata, &status) : 0;
    if (!error) {
        char pathname[DARWIN_PATH_MAX];
        const KernelMount *mount = NULL;
        if (kernel_files_describe_file_mount(files, resource, pathname, sizeof(pathname), &mount)) {
            mount = darwin_file_mount(files, resource);
            pathname[0] = 0;
        }
        darwin_volume_identity(&st, mount);
        char storage[DARWIN_PATH_MAX];
        const char *on = mount ? darwin_volume_root(files, mount, pathname, st.dev, storage) : NULL;
        error = darwin_put_statfs(memory, output, mount, on, &status, st.dev);
    }
    guest_file_release(file);
    return error;
}

typedef struct {
    const GuestMemory *memory;
    uint64_t output;
    size_t count, capacity;
    int nowait;
    uint64_t devices[KERNEL_MOUNT_MAX * 2];
    KernelStatfs overlay_status;
    DarwinVolumeCache *collect;
} DarwinMountList;

// CarbonCore's FileIDTree needs one entry per device. Explicit mounts take
// precedence over backing devices discovered beneath the same guest root.
static int darwin_append_mount(DarwinMountList *list, const KernelMount *mount, KernelFsNode node,
                               const char *rest, const char *name) {
    KernelStat st = {0};
    if (!mount->ops->stat || mount->ops->stat(mount->fs, node, rest, 1, &st) ||
        (st.mode & KERNEL_S_IFMT) != KERNEL_S_IFDIR) return 0;
    darwin_volume_identity(&st, mount);
    uint64_t dev_key = (name && !strcmp(name, "/System/Volumes/Data")) ? (st.dev ^ 1u) : st.dev;
    for (size_t i = 0; i < list->count; ++i)
        if (list->devices[i] == dev_key) return 0;
    if (list->output) {
        KernelStatfs status = {0};
        // NOWAIT must still enumerate a mount when its server cannot supply statistics.
        // All paths on the root overlay report space on the same upper.
        if (mount->ops == &kernel_overlayfs_ops && !strcmp(mount->prefix, "/") && list->count) {
            status = list->overlay_status;
        } else if (mount->ops->statfs && !(list->nowait && mount->ops->statfs_needs_server) &&
            mount->ops->statfs(mount->fs, node, rest, &status)) {
            if (!list->nowait) return 0;
            status = (KernelStatfs){0};
        }
        if (!list->count) list->overlay_status = status;
        int error = darwin_put_statfs(list->memory, list->output + list->count * sizeof(DarwinStatfs64),
                                      mount, name, &status, st.dev);
        if (error) return error;
    }
    list->devices[list->count++] = dev_key;
    DarwinVolumeCache *cache = list->collect;
    if (cache) {
        if (cache->count == sizeof(cache->entries) / sizeof(cache->entries[0]) ||
            strlen(name) >= sizeof(cache->entries[0].path)) {
            list->collect = NULL; // Never reuse a truncated scan.
        } else {
            cache->entries[cache->count].device = st.dev;
            strcpy(cache->entries[cache->count++].path, name);
        }
    }
    return 0;
}

// Darwin's auxiliary volumes can be mounted inside a single DirFs or
// overlay. Discover them through guest directory entries and path resolution
// so a whiteout, symlink or inaccessible directory cannot expose a lower mount.
static int darwin_system_volumes(KernelFiles *files, const KernelMount *root, DarwinMountList *list) {
    const char directory[] = "/System/Volumes";
    GuestFileDescription *dir;
    if (kernel_files_open(files, directory, KOPEN_DIRECTORY | KOPEN_NOFOLLOW, &dir)) {
        list->collect = NULL;
        return 0;
    }
    const GuestFdResource *resource = guest_file_resource(dir);
    int error = 0;
    unsigned char entries[2048];
    while (resource->ops && resource->ops->getdents && list->count < list->capacity && !error) {
        int64_t n = kernel_overlayfs_volume_dirents(resource, entries, sizeof(entries));
        if (n < 0) list->collect = NULL;
        if (n <= 0) break;
        for (size_t at = 0; at < (size_t)n && list->count < list->capacity;) {
            enum { LINUX_NAME = 19 };
            uint16_t length;
            if ((size_t)n - at <= LINUX_NAME) { error = -LINUX_EIO; break; }
            memcpy(&length, entries + at + 16, sizeof(length));
            if (length <= LINUX_NAME || length > (size_t)n - at) { error = -LINUX_EIO; break; }
            const char *leaf = (const char *)entries + at + LINUX_NAME;
            at += length;
            if (!memchr(leaf, 0, length - LINUX_NAME)) { error = -LINUX_EIO; break; }
            if (!*leaf || !strcmp(leaf, ".") || !strcmp(leaf, "..") || strchr(leaf, '/')) continue;
            char name[DARWIN_PATH_MAX];
            size_t size = strlen(leaf) + 1;
            if (size > sizeof(name) - sizeof(directory)) continue;
            memcpy(name, directory, sizeof(directory) - 1);
            name[sizeof(directory) - 1] = '/';
            memcpy(name + sizeof(directory), leaf, size);
            KernelPath path;
            if (kernel_path_resolve(files, KERNEL_AT_FDCWD, name, 0, &path)) continue;
            if (path.mount == root)
                error = darwin_append_mount(list, path.mount, path.node, path.rest, name);
            kernel_path_release(&path);
            if (error) break;
        }
    }
    guest_file_release(dir);
    return error;
}

// A count followed by a fetch is common. Do not serialize filesystem I/O
// on the Mach ABI lock or make another thread wait for a scan in progress.
static int darwin_auxiliary_mounts(KernelTask *task, const KernelMount *root, DarwinMountList *list) {
    KernelFiles *files = task->process->files;
    DarwinVolumeCache *cache = &task->process->darwin.volume_cache;
    if (root->ops != &kernel_overlayfs_ops || files->fs->root.mount ||
        !list->count || __atomic_exchange_n(&cache->busy, 1, __ATOMIC_ACQUIRE))
        return darwin_system_volumes(files, root, list);

    const KernelCredentials *cred = kernel_task_cred(task);
    uint64_t generation = kernel_dcache_generation();
    int error = 0;
    if (list->nowait && cache->expires > kernel_clock_monotonic_ns() &&
        cache->generation == generation && cache->space == files->fs->space_seen &&
        cache->mount_id == files->fs->next_mountinfo_id && cache->root_device == list->devices[0] &&
        cache->uid == cred->fsuid && cache->gid == cred->fsgid) {
        for (unsigned i = 0; i < cache->count && list->count < list->capacity; ++i) {
            if (list->output) {
                error = darwin_put_statfs(list->memory, list->output + list->count * sizeof(DarwinStatfs64),
                                          root, cache->entries[i].path, &list->overlay_status, cache->entries[i].device);
                if (error) break;
            }
            ++list->count;
        }
    } else {
        cache->expires = 0;
        cache->count = 0;
        list->collect = cache;
        error = darwin_system_volumes(files, root, list);
        if (!error && list->collect && list->count < list->capacity && generation == kernel_dcache_generation()) {
            cache->generation = generation;
            cache->space = files->fs->space_seen;
            cache->mount_id = files->fs->next_mountinfo_id;
            cache->uid = cred->fsuid;
            cache->gid = cred->fsgid;
            cache->root_device = list->devices[0];
            // Bound staleness of mount changes outside the guest namespace.
            cache->expires = kernel_clock_monotonic_ns() + 200000000;
        }
    }
    __atomic_store_n(&cache->busy, 0, __ATOMIC_RELEASE);
    return error;
}

static int64_t darwin_getfsstat(KernelTask *task, const GuestMemory *memory, const uint64_t args[8]) {
    enum { MNT_WAIT = 1, MNT_NOWAIT = 2, MNT_DWAIT = 4 };
    KernelFiles *files = task->process->files;
    const int32_t length = (int32_t)args[1];
    const int nowait = (args[2] & (MNT_WAIT | MNT_NOWAIT | MNT_DWAIT)) == MNT_NOWAIT;
    if (!files || !files->fs) return -LINUX_ENOSYS;
    if (length < 0 || !guest_user_range((GuestAddress){args[0]}, args[0] ? (size_t)length : 0))
        return -LINUX_EINVAL;
    KernelPath root;
    int error = kernel_path_resolve(files, KERNEL_AT_FDCWD, "/", KERNEL_PATH_FOLLOW, &root);
    if (error) return error;
    DarwinMountList list = {.memory = memory, .output = args[0], .nowait = nowait};
    list.capacity = sizeof(list.devices) / sizeof(list.devices[0]);
    if (list.output && (size_t)length / sizeof(DarwinStatfs64) < list.capacity)
        list.capacity = (size_t)length / sizeof(DarwinStatfs64);
    const char *prefix = files->fs->root.path;
    const size_t prefix_length = strlen(prefix);
    for (int pass = 0; pass < 2 && !error; ++pass) {
        for (unsigned i = 0; i < files->fs->mount_count && list.count < list.capacity; ++i) {
            const KernelMount *mount = &files->fs->mounts[i];
            if (mount->detached) continue;
            if ((pass == 0) != (mount == root.mount)) continue;
            const char *name = mount->prefix;
            if (mount == root.mount) {
                name = "/";
            } else if (prefix_length > 1) {
                if (strncmp(name, prefix, prefix_length) || name[prefix_length] != '/') continue;
                name += prefix_length;
            }
            KernelFsNode node = mount == root.mount ? root.node : mount->root;
            const char *rest = mount == root.mount ? root.rest : "";
            error = darwin_append_mount(&list, mount, node, rest, name);
            if (error) break;
        }
    }
    if (!error && list.count < list.capacity)
        error = darwin_auxiliary_mounts(task, root.mount, &list);
    kernel_path_release(&root);
    return error ? error : (int64_t)list.count;
}

static int64_t darwin_dirents(const GuestFdResource *resource, const GuestMemory *memory,
                              uint64_t output, size_t capacity, int64_t position) {
    enum { LINUX_NAME = 19, DARWIN_RECORD_BASE = 24 };
    const KernelFileOps *ops = resource->ops;
    unsigned char entries[8192];
    int64_t read = kernel_overlayfs_volume_dirents(resource, entries, sizeof(entries));
    if (read <= 0) return read;
    size_t at = 0, written = 0;
    int error = 0;
    while (at < (size_t)read) {
        const unsigned char *entry = entries + at;
        uint16_t record_length;
        if ((size_t)read - at <= LINUX_NAME) { error = -LINUX_EIO; break; }
        memcpy(&record_length, entry + 16, sizeof(record_length));
        if (record_length <= LINUX_NAME || record_length > (size_t)read - at) { error = -LINUX_EIO; break; }
        const char *name = (const char *)entry + LINUX_NAME;
        size_t available = record_length - LINUX_NAME;
        size_t name_length = strnlen(name, available);
        if (name_length == available || name_length >= DARWIN_PATH_MAX) { error = -LINUX_EIO; break; }
        uint16_t size = (uint16_t)((DARWIN_RECORD_BASE + name_length + 1 + 7) & ~7u);
        if (size > capacity - written) { if (!written) error = -LINUX_EINVAL; break; }
        unsigned char record[DARWIN_RECORD_BASE + DARWIN_PATH_MAX + 7] = {0};
        uint16_t length = (uint16_t)name_length;
        memcpy(record, entry, 16); // inode and next directory position
        memcpy(record + 16, &size, sizeof(size));
        memcpy(record + 18, &length, sizeof(length));
        record[20] = entry[18];
        memcpy(record + 21, name, name_length);
        error = guest_copy_out(memory, output + written, record, size);
        if (error) break;
        memcpy(&position, entry + 8, sizeof(position));
        at += record_length;
        written += size;
    }
    if (at < (size_t)read) {
        int64_t seek = ops->lseek(resource->metadata, position, 0);
        if (seek < 0) return seek;
    }
    return error ? error : (int64_t)written;
}

static int64_t darwin_getdirentries64(KernelTask *task, const GuestMemory *memory, const uint64_t args[8]) {
    const int extended = args[2] >= 1024;
    uint64_t capacity = args[2] - (extended ? sizeof(uint32_t) : 0);
    if (!capacity || args[1] > UINT64_MAX - args[2]) return -LINUX_EINVAL;
    GuestFileDescription *file = guest_fd_acquire(task->process->files->table, (int)args[0]);
    if (!file) return -LINUX_EBADF;
    const GuestFdResource *resource = guest_file_resource(file);
    int64_t result = -LINUX_ENOTDIR;
    if (resource->ops && resource->ops->getdents && resource->ops->lseek) {
        guest_file_position_lock(file);
        int64_t position = resource->ops->lseek(resource->metadata, 0, 1);
        result = position < 0 ? position : darwin_dirents(resource, memory, args[1], (size_t)capacity, position);
        guest_file_position_unlock(file);
        if (result >= 0) {
            int error = guest_copy_out(memory, args[3], &position, sizeof(position));
            uint32_t flags = result == 0 ? 1 : 0; // GETDIRENTRIES64_EOF
            if (!error && extended) error = guest_copy_out(memory, args[1] + capacity, &flags, sizeof(flags));
            if (error) result = error;
        }
    }
    guest_file_release(file);
    return result;
}

static int64_t darwin_utimes(KernelTask *task, const GuestMemory *memory, uint64_t object,
                             uint64_t address, int by_fd) {
    struct { int64_t sec; int32_t usec, pad; } input[2];
    KernelTimespec times[2];
    if (address) {
        if (guest_copy_in(memory, address, input, sizeof(input))) return -LINUX_EFAULT;
        for (unsigned i = 0; i < 2; ++i) {
            if (input[i].usec < 0 || input[i].usec >= 1000000) return -LINUX_EINVAL;
            times[i] = (KernelTimespec){input[i].sec, (int64_t)input[i].usec * 1000};
        }
    }
    return kernel_files_set_times(task->process->files, memory, by_fd ? (int)object : KERNEL_AT_FDCWD,
                                  by_fd ? 0 : object, 0, address ? times : NULL);
}

static int64_t darwin_chflags_at(KernelTask *task, int dirfd, uint64_t path_addr, uint32_t flags, int nofollow) {
    char path[DARWIN_PATH_MAX];
    int error = guest_copy_string(task->process->memory, path_addr, path, sizeof(path));
    if (error) return error;
    if (dirfd == DARWIN_AT_FDCWD) dirfd = KERNEL_AT_FDCWD;
    return darwin_apply_file_flags(task, dirfd, path, flags, nofollow);
}

enum {
    DARWIN_CMN_FLAGS = 0x00040000u,
    DARWIN_CMN_BKUPTIME = 0x00002000u,
    DARWIN_CMN_FNDRINFO = 0x00004000u,
    DARWIN_CMN_EXTENDED_SECURITY = 0x00400000u,
    DARWIN_CMN_UUID = 0x00800000u,
    DARWIN_CMN_GRPUUID = 0x01000000u,
    DARWIN_CMN_ADDEDTIME = 0x10000000u,
    DARWIN_CMN_DATA_PROTECT_FLAGS = 0x40000000u,
    DARWIN_CMN_SETMASK = 0x51c7ff00u,
    DARWIN_FSOPT_NOINMEMUPDATE = 0x00000002u,
    DARWIN_FSOPT_NOFOLLOW_ANY = 0x00000800u,
};

static int64_t darwin_setattrlist(KernelTask *task, const GuestMemory *memory, int fd,
                                 uint64_t path, const uint64_t attributes[4]) {
    DarwinAttrList request;
    if (guest_copy_in(memory, attributes[0], &request, sizeof(request))) return -LINUX_EFAULT;
    if (request.count != 5) return -LINUX_EINVAL;
    uint64_t options = attributes[3];
    if (request.volume || request.directory || request.file || request.fork ||
        (request.common & ~DARWIN_CMN_SETMASK) ||
        (options & ~(uint64_t)(DARWIN_FSOPT_NOFOLLOW | DARWIN_FSOPT_NOINMEMUPDATE |
                               DARWIN_FSOPT_NOFOLLOW_ANY))) {
        return -LINUX_EOPNOTSUPP;
    }

    uint64_t buf_addr = attributes[1];
    uint64_t buf_size = attributes[2];
    uint64_t cursor = 0;
    int nofollow = !!(options & (DARWIN_FSOPT_NOFOLLOW | DARWIN_FSOPT_NOFOLLOW_ANY));
    uint64_t at_flags = nofollow ? KERNEL_AT_SYMLINK_NOFOLLOW : 0;

    int has_times = 0;
    KernelTimespec times[2] = {{0, KERNEL_UTIME_OMIT}, {0, KERNEL_UTIME_OMIT}};
    int has_owner = 0, has_group = 0, has_mode = 0, has_flags = 0;
    uint32_t owner_id = UINT32_MAX, group_id = UINT32_MAX, access_mask = 0, file_flags = 0;

    // XNU packs attributes in ascending bit order with no padding between fields.
    if (request.common & 0x00000100u) { // ATTR_CMN_SCRIPT
        if (buf_size - cursor < 4) return -LINUX_EINVAL;
        cursor += 4;
    }
    static const uint32_t time_bits[5] = {
        0x00000200u, // ATTR_CMN_CRTIME
        0x00000400u, // ATTR_CMN_MODTIME
        0x00000800u, // ATTR_CMN_CHGTIME
        0x00001000u, // ATTR_CMN_ACCTIME
        DARWIN_CMN_BKUPTIME,
    };
    for (unsigned i = 0; i < 5; ++i) {
        if (!(request.common & time_bits[i])) continue;
        if (buf_size - cursor < sizeof(DarwinTimespec)) return -LINUX_EINVAL;
        DarwinTimespec ts;
        if (guest_copy_in(memory, buf_addr + cursor, &ts, sizeof(ts))) return -LINUX_EFAULT;
        if (ts.nsec < 0 || ts.nsec >= 1000000000) return -LINUX_EINVAL;
        cursor += sizeof(ts);
        if (time_bits[i] == DARWIN_ATTR_CMN_MODTIME) {
            times[1] = (KernelTimespec){ts.sec, ts.nsec};
            has_times = 1;
        } else if (time_bits[i] == DARWIN_ATTR_CMN_ACCTIME) {
            times[0] = (KernelTimespec){ts.sec, ts.nsec};
            has_times = 1;
        }
    }
    if (request.common & DARWIN_CMN_FNDRINFO) {
        if (buf_size - cursor < 32) return -LINUX_EINVAL;
        cursor += 32;
    }
    if (request.common & 0x00008000u) { // ATTR_CMN_OWNERID
        if (buf_size - cursor < 4) return -LINUX_EINVAL;
        if (guest_copy_in(memory, buf_addr + cursor, &owner_id, sizeof(owner_id))) return -LINUX_EFAULT;
        cursor += 4;
        has_owner = 1;
    }
    if (request.common & 0x00010000u) { // ATTR_CMN_GRPID
        if (buf_size - cursor < 4) return -LINUX_EINVAL;
        if (guest_copy_in(memory, buf_addr + cursor, &group_id, sizeof(group_id))) return -LINUX_EFAULT;
        cursor += 4;
        has_group = 1;
    }
    if (request.common & 0x00020000u) { // ATTR_CMN_ACCESSMASK
        if (buf_size - cursor < 4) return -LINUX_EINVAL;
        if (guest_copy_in(memory, buf_addr + cursor, &access_mask, sizeof(access_mask))) return -LINUX_EFAULT;
        cursor += 4;
        has_mode = 1;
    }
    if (request.common & DARWIN_CMN_FLAGS) {
        if (buf_size - cursor < 4) return -LINUX_EINVAL;
        if (guest_copy_in(memory, buf_addr + cursor, &file_flags, sizeof(file_flags))) return -LINUX_EFAULT;
        cursor += 4;
        has_flags = 1;
    }
    if (request.common & DARWIN_CMN_EXTENDED_SECURITY) {
        struct { int32_t offset; uint32_t length; } ref;
        if (buf_size - cursor < sizeof(ref)) return -LINUX_EINVAL;
        if (guest_copy_in(memory, buf_addr + cursor, &ref, sizeof(ref))) return -LINUX_EFAULT;
        if (ref.length > 0 &&
            (ref.offset < 0 || (uint64_t)ref.offset > buf_size - cursor ||
             ref.length > buf_size - cursor - (uint64_t)ref.offset)) {
            return -LINUX_EINVAL;
        }
        cursor += sizeof(ref);
    }
    if (request.common & DARWIN_CMN_UUID) {
        if (buf_size - cursor < 16) return -LINUX_EINVAL;
        cursor += 16;
    }
    if (request.common & DARWIN_CMN_GRPUUID) {
        if (buf_size - cursor < 16) return -LINUX_EINVAL;
        cursor += 16;
    }
    if (request.common & DARWIN_CMN_ADDEDTIME) {
        if (buf_size - cursor < sizeof(DarwinTimespec)) return -LINUX_EINVAL;
        DarwinTimespec ts;
        if (guest_copy_in(memory, buf_addr + cursor, &ts, sizeof(ts))) return -LINUX_EFAULT;
        if (ts.nsec < 0 || ts.nsec >= 1000000000) return -LINUX_EINVAL;
        cursor += sizeof(ts);
    }
    if (request.common & DARWIN_CMN_DATA_PROTECT_FLAGS) {
        if (buf_size - cursor < 4) return -LINUX_EINVAL;
        cursor += 4;
    }

    int applied = 0;
    if (has_owner || has_group) {
        int64_t error = path
            ? kernel_files_operation(task->process->files, memory, KFILE_FCHOWNAT,
                                     (const uint64_t[6]){(uint64_t)(int64_t)fd, path, owner_id, group_id, at_flags})
            : kernel_files_operation(task->process->files, memory, KFILE_FCHOWN,
                                     (const uint64_t[6]){(uint64_t)(int64_t)fd, owner_id, group_id});
        if (error) return error;
        applied = 1;
    }
    if (has_mode) {
        int64_t error = path
            ? kernel_files_operation(task->process->files, memory, KFILE_FCHMODAT,
                                     (const uint64_t[6]){(uint64_t)(int64_t)fd, path, access_mask & 07777u, at_flags})
            : kernel_files_operation(task->process->files, memory, KFILE_FCHMOD,
                                     (const uint64_t[6]){(uint64_t)(int64_t)fd, access_mask & 07777u});
        if (error) return error;
        applied = 1;
    }
    if (has_flags) {
        int64_t error = path ? darwin_chflags_at(task, fd, path, file_flags, nofollow)
                             : darwin_fchflags(task, fd, file_flags);
        if (error) return error;
        applied = 1;
    }
    if (has_times || !applied) {
        return kernel_files_set_times(task->process->files, memory, fd, path, at_flags, times);
    }
    return 0;
}

enum {
    DARWIN_CMN_NAME = 0x00000001u,
    DARWIN_CMN_DEVID = 0x00000002u,
    DARWIN_CMN_FSID = 0x00000004u,
    DARWIN_CMN_OBJTYPE = 0x00000008u,
    DARWIN_CMN_OBJTAG = 0x00000010u,
    DARWIN_CMN_OBJID = 0x00000020u,
    DARWIN_CMN_OBJPERMANENTID = 0x00000040u,
    DARWIN_CMN_PAROBJID = 0x00000080u,
    DARWIN_CMN_SCRIPT = 0x00000100u,
    DARWIN_CMN_CRTIME = 0x00000200u,
    DARWIN_CMN_MODTIME = 0x00000400u,
    DARWIN_CMN_CHGTIME = 0x00000800u,
    DARWIN_CMN_ACCTIME = 0x00001000u,
    DARWIN_CMN_OWNERID = 0x00008000u,
    DARWIN_CMN_GRPID = 0x00010000u,
    DARWIN_CMN_ACCESSMASK = 0x00020000u,
    DARWIN_CMN_USERACCESS = 0x00200000u,
    DARWIN_CMN_FILEID = 0x02000000u,
    DARWIN_CMN_FULLPATH = 0x08000000u,
    DARWIN_CMN_ERROR = 0x20000000u,
    DARWIN_CMN_RETURNED_ATTRS = 0x80000000u,
    DARWIN_CMN_SUPPORTED = DARWIN_CMN_NAME | DARWIN_CMN_DEVID | DARWIN_CMN_FSID | DARWIN_CMN_OBJTYPE |
                           DARWIN_CMN_OBJID | DARWIN_CMN_CRTIME | DARWIN_CMN_MODTIME | DARWIN_CMN_CHGTIME |
                           DARWIN_CMN_ACCTIME | DARWIN_CMN_OWNERID | DARWIN_CMN_GRPID | DARWIN_CMN_ACCESSMASK |
                           DARWIN_CMN_FLAGS | DARWIN_CMN_USERACCESS | DARWIN_CMN_FILEID | DARWIN_CMN_FULLPATH |
                           DARWIN_CMN_RETURNED_ATTRS,

    DARWIN_DIR_LINKCOUNT = 0x00000001u,
    DARWIN_DIR_MOUNTSTATUS = 0x00000004u,
    DARWIN_DIR_ALLOCSIZE = 0x00000008u,
    DARWIN_DIR_IOBLOCKSIZE = 0x00000010u,
    DARWIN_DIR_DATALENGTH = 0x00000020u,
    DARWIN_DIR_SUPPORTED = DARWIN_DIR_LINKCOUNT | DARWIN_DIR_MOUNTSTATUS | DARWIN_DIR_ALLOCSIZE |
                           DARWIN_DIR_IOBLOCKSIZE | DARWIN_DIR_DATALENGTH,
    DARWIN_FILE_LINKCOUNT = 0x00000001u,
    DARWIN_FILE_TOTALSIZE = 0x00000002u,
    DARWIN_FILE_ALLOCSIZE = 0x00000004u,
    DARWIN_FILE_IOBLOCKSIZE = 0x00000008u,
    DARWIN_FILE_DEVTYPE = 0x00000020u,
    DARWIN_FILE_DATALENGTH = 0x00000200u,
    DARWIN_FILE_DATAALLOCSIZE = 0x00000400u,
    DARWIN_FILE_RSRCLENGTH = 0x00001000u,
    DARWIN_FILE_RSRCALLOCSIZE = 0x00002000u,
    DARWIN_FILE_SUPPORTED = DARWIN_FILE_LINKCOUNT | DARWIN_FILE_TOTALSIZE | DARWIN_FILE_ALLOCSIZE |
                            DARWIN_FILE_IOBLOCKSIZE | DARWIN_FILE_DEVTYPE | DARWIN_FILE_DATALENGTH |
                            DARWIN_FILE_DATAALLOCSIZE | DARWIN_FILE_RSRCLENGTH | DARWIN_FILE_RSRCALLOCSIZE,
    DARWIN_VOL_FSTYPE = 0x00000001u,
    DARWIN_VOL_SIGNATURE = 0x00000002u,
    DARWIN_VOL_SIZE = 0x00000004u,
    DARWIN_VOL_SPACEFREE = 0x00000008u,
    DARWIN_VOL_SPACEAVAIL = 0x00000010u,
    DARWIN_VOL_MINALLOCATION = 0x00000020u,
    DARWIN_VOL_ALLOCATIONCLUMP = 0x00000040u,
    DARWIN_VOL_IOBLOCKSIZE = 0x00000080u,
    DARWIN_VOL_OBJCOUNT = 0x00000100u,
    DARWIN_VOL_FILECOUNT = 0x00000200u,
    DARWIN_VOL_DIRCOUNT = 0x00000400u,
    DARWIN_VOL_MAXOBJCOUNT = 0x00000800u,
    DARWIN_VOL_MOUNTPOINT = 0x00001000u,
    DARWIN_VOL_NAME = 0x00002000u,
    DARWIN_VOL_MOUNTFLAGS = 0x00004000u,
    DARWIN_VOL_MOUNTEDDEVICE = 0x00008000u,
    DARWIN_VOL_ENCODINGSUSED = 0x00010000u,
    DARWIN_VOL_CAPABILITIES = 0x00020000u,
    DARWIN_VOL_UUID = 0x00040000u,
    DARWIN_VOL_MOUNTEXTFLAGS = 0x00080000u,
    DARWIN_VOL_FSTYPENAME = 0x00100000u,
    DARWIN_VOL_FSSUBTYPE = 0x00200000u,
    DARWIN_VOL_OWNER = 0x00400000u,
    DARWIN_VOL_SPACEUSED = 0x00800000u,
    DARWIN_VOL_QUOTA_SIZE = 0x10000000u,
    DARWIN_VOL_RESERVED_SIZE = 0x20000000u,
    DARWIN_VOL_ATTRIBUTES = 0x40000000u,
    DARWIN_VOL_INFO = 0x80000000u,
    DARWIN_VOL_SUPPORTED = DARWIN_VOL_FSTYPE | DARWIN_VOL_SIGNATURE | DARWIN_VOL_SIZE | DARWIN_VOL_SPACEFREE |
                           DARWIN_VOL_SPACEAVAIL | DARWIN_VOL_MINALLOCATION | DARWIN_VOL_ALLOCATIONCLUMP |
                           DARWIN_VOL_IOBLOCKSIZE | DARWIN_VOL_OBJCOUNT | DARWIN_VOL_FILECOUNT | DARWIN_VOL_DIRCOUNT |
                           DARWIN_VOL_MAXOBJCOUNT | DARWIN_VOL_MOUNTPOINT | DARWIN_VOL_NAME | DARWIN_VOL_MOUNTFLAGS |
                           DARWIN_VOL_MOUNTEDDEVICE | DARWIN_VOL_ENCODINGSUSED | DARWIN_VOL_CAPABILITIES |
                           DARWIN_VOL_UUID | DARWIN_VOL_MOUNTEXTFLAGS | DARWIN_VOL_FSTYPENAME | DARWIN_VOL_FSSUBTYPE |
                           DARWIN_VOL_OWNER | DARWIN_VOL_SPACEUSED | DARWIN_VOL_QUOTA_SIZE | DARWIN_VOL_RESERVED_SIZE |
                           DARWIN_VOL_ATTRIBUTES | DARWIN_VOL_INFO,
};

static void darwin_attrlist_pack_str(uint8_t *out, size_t *pos, size_t cap, size_t ref_pos, const char *str) {
    if (!ref_pos) return;
    if (!str) str = "";
    size_t len = strlen(str) + 1;
    if (*pos + len > cap) len = cap > *pos ? cap - *pos : 0;
    int32_t off = (int32_t)(*pos - ref_pos);
    uint32_t ulen = (uint32_t)len;
    memcpy(out + ref_pos, &off, 4);
    memcpy(out + ref_pos + 4, &ulen, 4);
    if (len) {
        memcpy(out + *pos, str, len);
        out[*pos + len - 1] = '\0';
    }
    *pos += (len + 3u) & ~3u;
}

static size_t darwin_pack_device(uint8_t *out, uint32_t cmn, uint32_t dev, const KernelMount *owner) {
    size_t pos = 0;
    if (cmn & DARWIN_CMN_DEVID) {
        memcpy(out, &dev, sizeof(dev));
        pos += sizeof(dev);
    }
    if (cmn & DARWIN_CMN_FSID) {
        const char *on = owner ? owner->prefix : "/";
        uint32_t fsid[2] = {dev, darwin_mount_type(owner, on)};
        memcpy(out + pos, fsid, sizeof(fsid));
        pos += sizeof(fsid);
    }
    return pos;
}

static uint32_t darwin_user_access(const KernelTask *task, const KernelStat *st) {
    const KernelCredentials *cred = kernel_task_cred(task);
    uint32_t mode = st->mode;
    int is_dir = (mode & KERNEL_S_IFMT) == KERNEL_S_IFDIR;
    if (cred->euid == 0) {
        return 4u | 2u | ((is_dir || (mode & 0111u)) ? 1u : 0u);
    }
    uint32_t shift = (cred->euid == st->uid) ? 6u : ((cred->egid == st->gid) ? 3u : 0u);
    return (mode >> shift) & 7u;
}

static int darwin_pack_attrlist(const KernelTask *task, KernelFiles *files, const DarwinHost *darwin,
                                const GuestMemory *memory,
                                const GuestFileDescription *file, const char *path_hint,
                                const KernelStat *st, const char *fullpath, const KernelMount *owner,
                                uint32_t cmn, uint32_t vol, uint32_t dir, uint32_t file_attrs,
                                uint64_t buffer, size_t capacity,
                                uint64_t options) {
    enum { REPORT_FULLSIZE = 4, PACK_INVAL_ATTRS = 8 };
    uint8_t out[384 + 3 * DARWIN_PATH_MAX];
    memset(out, 0, sizeof(out));
    size_t pos = sizeof(uint32_t);
    size_t name_ref_pos = 0, full_ref_pos = 0;
    size_t mnt_ref_pos = 0, vname_ref_pos = 0, mdev_ref_pos = 0, fstype_ref_pos = 0;

    if ((st->mode & KERNEL_S_IFMT) == KERNEL_S_IFDIR) file_attrs = 0;
    else dir = 0;
    size_t padding = 0;
    if (cmn & DARWIN_CMN_RETURNED_ATTRS) {
        uint32_t ret_attrs[5] = {cmn, vol & ~DARWIN_VOL_INFO, dir, file_attrs, 0};
        // Volume records reserve legacy slots even when their bits are
        // absent from the returned mask. Without PACK_INVAL_ATTRS the
        // following fields move up and the unused space trails the record.
        if (vol) {
            ret_attrs[0] &= ~(DARWIN_CMN_OBJTYPE | DARWIN_CMN_OBJID | DARWIN_CMN_PAROBJID);
            ret_attrs[1] &= ~DARWIN_VOL_ENCODINGSUSED;
            if (!(options & PACK_INVAL_ATTRS)) {
                if (cmn & DARWIN_CMN_OBJTYPE) padding += 4;
                if (cmn & DARWIN_CMN_OBJID) padding += 8;
                if (cmn & DARWIN_CMN_PAROBJID) padding += 8;
                if (vol & DARWIN_VOL_ENCODINGSUSED) padding += 8;
                cmn = ret_attrs[0];
                vol &= ~DARWIN_VOL_ENCODINGSUSED;
            }
        }
        memcpy(out + pos, ret_attrs, sizeof(ret_attrs));
        pos += sizeof(ret_attrs);
    }
    if (cmn & DARWIN_CMN_NAME) { name_ref_pos = pos; pos += 8; }
    pos += darwin_pack_device(out + pos, cmn, (uint32_t)st->dev, owner);
    if (cmn & DARWIN_CMN_OBJTYPE) {
        static const uint8_t vtypes[16] = {
            [010] = 1, [004] = 2, [006] = 3, [002] = 4, [012] = 5, [014] = 6, [001] = 7,
        };
        uint32_t objtype = vol ? 0 : vtypes[(st->mode >> 12) & 017];
        memcpy(out + pos, &objtype, 4);
        pos += 4;
    }
    if (cmn & DARWIN_CMN_OBJID) {
        uint32_t objid[2] = {(uint32_t)st->ino, (uint32_t)(st->ino >> 32)};
        if (!vol) memcpy(out + pos, objid, 8);
        pos += 8;
    }
    // Legacy volume records reserve zeroed object slots and use the
    // Unicode text encoding. Neither field describes a directory entry.
    if (cmn & DARWIN_CMN_PAROBJID) pos += 8;
    if (cmn & DARWIN_CMN_SCRIPT) {
        uint32_t encoding = 0x7e;
        memcpy(out + pos, &encoding, sizeof(encoding));
        pos += sizeof(encoding);
    }
    if (cmn & DARWIN_CMN_CRTIME) {
        DarwinTimespec ts = {st->btime.sec, st->btime.nsec};
        memcpy(out + pos, &ts, sizeof(ts));
        pos += sizeof(ts);
    }
    if (cmn & DARWIN_CMN_MODTIME) {
        DarwinTimespec ts = {st->mtime.sec, st->mtime.nsec};
        memcpy(out + pos, &ts, sizeof(ts));
        pos += sizeof(ts);
    }
    if (cmn & DARWIN_CMN_CHGTIME) {
        DarwinTimespec ts = {st->ctime.sec, st->ctime.nsec};
        memcpy(out + pos, &ts, sizeof(ts));
        pos += sizeof(ts);
    }
    if (cmn & DARWIN_CMN_ACCTIME) {
        DarwinTimespec ts = {st->atime.sec, st->atime.nsec};
        memcpy(out + pos, &ts, sizeof(ts));
        pos += sizeof(ts);
    }
    if (cmn & DARWIN_CMN_OWNERID) { uint32_t uid = st->uid; memcpy(out + pos, &uid, 4); pos += 4; }
    if (cmn & DARWIN_CMN_GRPID) { uint32_t gid = st->gid; memcpy(out + pos, &gid, 4); pos += 4; }
    char volume_root[DARWIN_PATH_MAX];
    const char *mounted_on = "/";
    const char *vol_name = "Macintosh HD";
    char mdev_buf[32];
    const char *mounted_from = "/dev/disk1s1";
    const char *fstype_name = "apfs";

    const KernelMount *mount = NULL;
    const char *rest = NULL;
    KernelStat root = {0};
    const KernelStat *access = st;
    const char *lookup_path = NULL;
    if (vol) {
        lookup_path = (fullpath && *fullpath) ? fullpath : (path_hint && *path_hint ? path_hint : "/");
        if (files) mount = kernel_files_find_mount(files, lookup_path, &rest);
        // Some generated descriptors have an owner but no printable path.
        // Their fallback name "/" must not supply the boot volume's UUID.
        if (owner && owner != mount) {
            mount = owner;
            lookup_path = owner->prefix;
            rest = "";
        }
        mounted_on = darwin_volume_root(files, mount, lookup_path, st->dev, volume_root);
        if ((cmn & (DARWIN_CMN_ACCESSMASK | DARWIN_CMN_FLAGS | DARWIN_CMN_USERACCESS)) && strcmp(mounted_on, lookup_path)) {
            // Volume mode and flags belong to the mount point, even for a
            // query issued on a regular file below it.
            char path[KERNEL_PATH_MAX];
            size_t length = strlen(mounted_on);
            if (length >= sizeof(path)) return -LINUX_ENAMETOOLONG;
            memcpy(path, mounted_on, length + 1);
            int error = kernel_files_stat_named(files, KERNEL_AT_FDCWD, path, 0, &root, NULL, NULL, 0);
            if (error) return error;
            access = &root;
        }
    }
    if (cmn & DARWIN_CMN_ACCESSMASK) { uint32_t mode = access->mode; memcpy(out + pos, &mode, 4); pos += 4; }
    if (cmn & DARWIN_CMN_FLAGS) {
        uint32_t flags = darwin_directory_flags(access->file_flags);
        memcpy(out + pos, &flags, 4);
        pos += 4;
    }
    if (cmn & DARWIN_CMN_USERACCESS) {
        uint32_t ua = task ? darwin_user_access(task, access) : 0;
        if (mount && (mount->flags & KERNEL_MOUNT_READ_ONLY)) ua &= ~2u;
        memcpy(out + pos, &ua, 4);
        pos += 4;
    }
    if (cmn & DARWIN_CMN_FILEID) { uint64_t ino = st->ino; memcpy(out + pos, &ino, 8); pos += 8; }
    if (cmn & DARWIN_CMN_FULLPATH) { full_ref_pos = pos; pos += 8; }

    if (vol) {
        const GuestFdResource *resource = file ? guest_file_resource(file) : NULL;
        const int is_apfs = darwin_mount_type(mount, mounted_on) == 22u;
        fstype_name = is_apfs ? "apfs" : "vmia";
        mounted_from = is_apfs ? darwin_apfs_device_name(mounted_on, mdev_buf) : fstype_name;
        if (strcmp(mounted_on, "/") != 0) {
            const char *s = strrchr(mounted_on, '/');
            vol_name = (s && s[1]) ? s + 1 : mounted_on;
        }
        KernelStatfs sfs = {0};
        // Avoid a file server round trip for capability and identity queries.
        if (vol & (DARWIN_VOL_SIZE | DARWIN_VOL_SPACEFREE | DARWIN_VOL_SPACEAVAIL | DARWIN_VOL_SPACEUSED |
                   DARWIN_VOL_MINALLOCATION | DARWIN_VOL_ALLOCATIONCLUMP | DARWIN_VOL_IOBLOCKSIZE |
                   DARWIN_VOL_OBJCOUNT | DARWIN_VOL_FILECOUNT)) {
            if (resource && resource->ops && resource->ops->statfs) {
                (void)resource->ops->statfs(resource->metadata, &sfs);
            } else if (mount && mount->ops && mount->ops->statfs) {
                (void)mount->ops->statfs(mount->fs, mount->root, rest ? rest : "", &sfs);
            }
        }
        uint64_t bsize = darwin_allocation_size(&sfs);
        uint64_t iosize = sfs.f_bsize > 0 ? (uint64_t)sfs.f_bsize : bsize;
        int64_t vol_size = (int64_t)(sfs.f_blocks * bsize);
        int64_t vol_free = (int64_t)(sfs.f_bfree * bsize);
        int64_t vol_avail = (int64_t)(sfs.f_bavail * bsize);
        int64_t vol_used = sfs.f_blocks >= sfs.f_bfree ? (int64_t)((sfs.f_blocks - sfs.f_bfree) * bsize) : 0;

        DarwinFileVolume volume = {0};
        if (vol & (DARWIN_VOL_MOUNTFLAGS | DARWIN_VOL_CAPABILITIES)) {
            int error = (darwin && darwin->file_volume && resource)
                            ? darwin->file_volume(resource, &volume)
                            : -LINUX_EOPNOTSUPP;
            if (error == -LINUX_EOPNOTSUPP) {
                if (mount && (mount->flags & KERNEL_MOUNT_READ_ONLY)) volume.mount_flags |= DARWIN_MNT_RDONLY;
                if (lookup_path && !strncmp(lookup_path, "/System/", 8) && !darwin_is_system_volume_path(lookup_path)) {
                    volume.mount_flags |= DARWIN_MNT_RDONLY | DARWIN_MNT_ROOTFS;
                    volume.volume_format = volume.volume_format_valid = DARWIN_VOL_CAP_FMT_SEALED;
                }
            } else if (error) {
                return error;
            }
            volume.mount_flags |= DARWIN_MNT_LOCAL | (is_apfs ? DARWIN_MNT_DOVOLFS : DARWIN_MNT_DONTBROWSE);
            if (!strcmp(mounted_on, "/")) volume.mount_flags |= DARWIN_MNT_ROOTFS;
            if (darwin_is_system_volume_path(mounted_on)) {
                volume.mount_flags |= DARWIN_MNT_DONTBROWSE;
                volume.mount_flags &= ~DARWIN_MNT_ROOTFS;
            }
        }

        if (vol & DARWIN_VOL_FSTYPE) { uint32_t v = is_apfs ? 22u : 0u; memcpy(out + pos, &v, 4); pos += 4; }
        if (vol & DARWIN_VOL_SIGNATURE) { uint32_t v = is_apfs ? 0x4244u : 0x482bu; memcpy(out + pos, &v, 4); pos += 4; }
        if (vol & DARWIN_VOL_SIZE) { memcpy(out + pos, &vol_size, 8); pos += 8; }
        if (vol & DARWIN_VOL_SPACEFREE) { memcpy(out + pos, &vol_free, 8); pos += 8; }
        if (vol & DARWIN_VOL_SPACEAVAIL) { memcpy(out + pos, &vol_avail, 8); pos += 8; }
        if (vol & DARWIN_VOL_MINALLOCATION) { int64_t v = (int64_t)bsize; memcpy(out + pos, &v, 8); pos += 8; }
        if (vol & DARWIN_VOL_ALLOCATIONCLUMP) { int64_t v = (int64_t)bsize; memcpy(out + pos, &v, 8); pos += 8; }
        if (vol & DARWIN_VOL_IOBLOCKSIZE) { uint32_t v = (uint32_t)iosize; memcpy(out + pos, &v, 4); pos += 4; }
        if (vol & DARWIN_VOL_OBJCOUNT) { uint32_t v = (uint32_t)sfs.f_files; memcpy(out + pos, &v, 4); pos += 4; }
        if (vol & DARWIN_VOL_FILECOUNT) { uint32_t v = (uint32_t)sfs.f_files; memcpy(out + pos, &v, 4); pos += 4; }
        if (vol & DARWIN_VOL_DIRCOUNT) { uint32_t v = 0; memcpy(out + pos, &v, 4); pos += 4; }
        if (vol & DARWIN_VOL_MAXOBJCOUNT) { uint32_t v = UINT32_MAX; memcpy(out + pos, &v, 4); pos += 4; }
        if (vol & DARWIN_VOL_MOUNTPOINT) { mnt_ref_pos = pos; pos += 8; }
        if (vol & DARWIN_VOL_NAME) { vname_ref_pos = pos; pos += 8; }
        if (vol & DARWIN_VOL_MOUNTFLAGS) { memcpy(out + pos, &volume.mount_flags, 4); pos += 4; }
        if (vol & DARWIN_VOL_MOUNTEDDEVICE) { mdev_ref_pos = pos; pos += 8; }
        if (vol & DARWIN_VOL_ENCODINGSUSED) { uint64_t v = UINT64_MAX; memcpy(out + pos, &v, 8); pos += 8; }
        if (vol & DARWIN_VOL_CAPABILITIES) {
            const uint32_t caps[8] = {
                volume.volume_format, DARWIN_VOL_CAP_INT_ATTRLIST, 0, 0,
                volume.volume_format_valid, DARWIN_VOL_CAP_INT_ATTRLIST, 0, 0,
            };
            memcpy(out + pos, caps, sizeof(caps));
            pos += sizeof(caps);
        }
        if (vol & DARWIN_VOL_UUID) {
            uint64_t device = st->dev;
            uint8_t uuid[16] = {'V', 'M', 0, 0, 0, 0, 0x80, 0, 0x80, 'I', 'A', 0};
            if (!strcmp(mounted_on, "/")) {
                memcpy(uuid, darwin_device_media_uuid, sizeof(uuid));
            } else {
                for (unsigned i = 0; i < 4; ++i) {
                    uuid[2 + i] = (uint8_t)(device >> (8 * i));
                    uuid[12 + i] = (uint8_t)(device >> (32 + 8 * i));
                }
            }
            memcpy(out + pos, uuid, sizeof(uuid));
            pos += sizeof(uuid);
        }
        if (vol & DARWIN_VOL_MOUNTEXTFLAGS) { uint32_t v = 0; memcpy(out + pos, &v, 4); pos += 4; }
        if (vol & DARWIN_VOL_FSTYPENAME) { fstype_ref_pos = pos; pos += 8; }
        if (vol & DARWIN_VOL_FSSUBTYPE) { uint32_t v = 0; memcpy(out + pos, &v, 4); pos += 4; }
        if (vol & DARWIN_VOL_OWNER) { uint32_t v = 0; memcpy(out + pos, &v, 4); pos += 4; }
        if (vol & DARWIN_VOL_SPACEUSED) { memcpy(out + pos, &vol_used, 8); pos += 8; }
        if (vol & DARWIN_VOL_QUOTA_SIZE) { int64_t v = 0; memcpy(out + pos, &v, 8); pos += 8; }
        if (vol & DARWIN_VOL_RESERVED_SIZE) { int64_t v = 0; memcpy(out + pos, &v, 8); pos += 8; }
        if (vol & DARWIN_VOL_ATTRIBUTES) {
            const uint32_t attributes[10] = {DARWIN_CMN_SUPPORTED, DARWIN_VOL_SUPPORTED,
                                             DARWIN_DIR_SUPPORTED, DARWIN_FILE_SUPPORTED};
            memcpy(out + pos, attributes, sizeof(attributes));
            pos += sizeof(attributes);
        }
    }

    // Fixed object-specific fields precede the payload of every attrreference_t.
    if (dir & DARWIN_DIR_LINKCOUNT) {
        uint32_t links = (uint32_t)st->nlink;
        memcpy(out + pos, &links, sizeof(links));
        pos += sizeof(links);
    }
    if (dir & DARWIN_DIR_MOUNTSTATUS) {
        const KernelMount *mount = files && fullpath && *fullpath ? kernel_files_find_mount(files, fullpath, NULL) : NULL;
        const char *on = darwin_volume_root(files, mount, fullpath, st->dev, volume_root);
        uint32_t status = mount && !strcmp(on, fullpath) ? 1u : 0u; // DIR_MNTSTATUS_MNTPOINT
        memcpy(out + pos, &status, sizeof(status));
        pos += sizeof(status);
    }
    if (dir & DARWIN_DIR_ALLOCSIZE) {
        int64_t v = (int64_t)st->blocks * 512;
        memcpy(out + pos, &v, sizeof(v));
        pos += sizeof(v);
    }
    if (dir & DARWIN_DIR_IOBLOCKSIZE) {
        uint32_t v = st->blksize > 0 ? (uint32_t)st->blksize : 4096u;
        memcpy(out + pos, &v, sizeof(v));
        pos += sizeof(v);
    }
    if (dir & DARWIN_DIR_DATALENGTH) {
        int64_t v = st->size;
        memcpy(out + pos, &v, sizeof(v));
        pos += sizeof(v);
    }
    if (file_attrs & DARWIN_FILE_LINKCOUNT) {
        uint32_t links = (uint32_t)st->nlink;
        memcpy(out + pos, &links, sizeof(links));
        pos += sizeof(links);
    }
    if (file_attrs & DARWIN_FILE_TOTALSIZE) {
        int64_t v = st->size;
        memcpy(out + pos, &v, sizeof(v));
        pos += sizeof(v);
    }
    if (file_attrs & DARWIN_FILE_ALLOCSIZE) {
        int64_t v = (int64_t)st->blocks * 512;
        memcpy(out + pos, &v, sizeof(v));
        pos += sizeof(v);
    }
    if (file_attrs & DARWIN_FILE_IOBLOCKSIZE) {
        uint32_t v = st->blksize > 0 ? (uint32_t)st->blksize : 4096u;
        memcpy(out + pos, &v, sizeof(v));
        pos += sizeof(v);
    }
    if (file_attrs & DARWIN_FILE_DEVTYPE) {
        uint32_t v = (uint32_t)st->rdev;
        memcpy(out + pos, &v, sizeof(v));
        pos += sizeof(v);
    }
    if (file_attrs & DARWIN_FILE_DATALENGTH) {
        int64_t v = st->size;
        memcpy(out + pos, &v, sizeof(v));
        pos += sizeof(v);
    }
    if (file_attrs & DARWIN_FILE_DATAALLOCSIZE) {
        int64_t v = (int64_t)st->blocks * 512;
        memcpy(out + pos, &v, sizeof(v));
        pos += sizeof(v);
    }
    if (file_attrs & DARWIN_FILE_RSRCLENGTH) {
        int64_t v = 0;
        memcpy(out + pos, &v, sizeof(v));
        pos += sizeof(v);
    }
    if (file_attrs & DARWIN_FILE_RSRCALLOCSIZE) {
        int64_t v = 0;
        memcpy(out + pos, &v, sizeof(v));
        pos += sizeof(v);
    }
    if (cmn & DARWIN_CMN_NAME) {
        const char *p = (fullpath && *fullpath) ? fullpath : "/";
        const char *slash = strrchr(p, '/');
        const char *base = (slash && slash[1]) ? slash + 1 : p;
        darwin_attrlist_pack_str(out, &pos, sizeof(out), name_ref_pos, base);
    }
    if (cmn & DARWIN_CMN_FULLPATH)
        darwin_attrlist_pack_str(out, &pos, sizeof(out), full_ref_pos, (fullpath && *fullpath) ? fullpath : "/");
    if (mnt_ref_pos) darwin_attrlist_pack_str(out, &pos, sizeof(out), mnt_ref_pos, mounted_on);
    if (vname_ref_pos) darwin_attrlist_pack_str(out, &pos, sizeof(out), vname_ref_pos, vol_name);
    if (mdev_ref_pos) darwin_attrlist_pack_str(out, &pos, sizeof(out), mdev_ref_pos, mounted_from);
    if (fstype_ref_pos) darwin_attrlist_pack_str(out, &pos, sizeof(out), fstype_ref_pos, fstype_name);

    if (pos > sizeof(out) - padding) return -LINUX_ERANGE;
    uint32_t total = (uint32_t)(pos + padding);
    size_t copied = capacity < total ? capacity : total;
    uint32_t reported = (options & REPORT_FULLSIZE) ? total : (uint32_t)copied;
    memcpy(out, &reported, sizeof(reported));
    return guest_copy_out(memory, buffer, out, copied);
}

// A volume selector such as ATTR_VOL_CAPABILITIES works without ATTR_VOL_INFO.
// Darwin accepts either volume or object-specific fields in one request.
static int darwin_select_attributes(DarwinAttrList *request, uint64_t options) {
    enum { PACK_INVAL_ATTRS = 8 };
    int partial = (request->common & DARWIN_CMN_RETURNED_ATTRS) != 0;
    if ((options & PACK_INVAL_ATTRS) && !partial) return -LINUX_EINVAL;
    if (request->volume && (request->directory || request->file)) return -LINUX_EINVAL;
    uint32_t common = DARWIN_CMN_SUPPORTED;
    if (request->volume) common |= DARWIN_CMN_SCRIPT | DARWIN_CMN_PAROBJID;
    if (!partial && ((!request->common && !request->volume && !request->directory && !request->file) ||
                     (request->common & ~common) ||
                     (request->volume & ~DARWIN_VOL_SUPPORTED) ||
                     (request->directory & ~DARWIN_DIR_SUPPORTED) ||
                     (request->file & ~DARWIN_FILE_SUPPORTED) || request->fork))
        return -LINUX_EOPNOTSUPP;
    request->common &= common;
    request->volume &= DARWIN_VOL_SUPPORTED;
    request->directory &= DARWIN_DIR_SUPPORTED;
    request->file &= DARWIN_FILE_SUPPORTED;
    return 0;
}

static int darwin_getattrlist(KernelTask *task, const DarwinHost *darwin,
                              const GuestMemory *memory, const uint64_t args[8]) {
    enum {
        BITMAP_COUNT = 5,
        NOFOLLOW = 1,
        REPORT_FULLSIZE = 4,
        PACK_INVAL_ATTRS = 8,
        ATTR_CMN_EXTENDED = 0x20,
        RETURN_REALDEV = 0x200,
        NOFOLLOW_ANY = 0x800,
    };
    DarwinAttrList request;
    if (guest_copy_in(memory, args[1], &request, sizeof(request))) return -LINUX_EFAULT;
    if (request.count != BITMAP_COUNT || request.reserved) return -LINUX_EINVAL;
    int error = darwin_select_attributes(&request, args[4]);
    if (error) return error;
    const uint32_t cmn = request.common, vol = request.volume, dir = request.directory;
    if (args[4] & ~(uint64_t)(NOFOLLOW | REPORT_FULLSIZE | PACK_INVAL_ATTRS |
                              ATTR_CMN_EXTENDED | RETURN_REALDEV | NOFOLLOW_ANY))
        return -LINUX_EOPNOTSUPP;
    if (args[3] < sizeof(uint32_t)) return -LINUX_ERANGE;
    char pathname[KERNEL_PATH_MAX];
    error = guest_copy_string(memory, args[0], pathname, DARWIN_PATH_MAX);
    if (error) return error;
    KernelFiles *files = task->process->files;
    KernelStat st = {0};
    char fullpath[DARWIN_PATH_MAX] = {0};
    const KernelMount *mount = NULL;
    GuestFileDescription *file = NULL;
    if (vol) {
        error = kernel_files_open(files, pathname, KOPEN_PATH | (args[4] & NOFOLLOW ? KOPEN_NOFOLLOW : 0), &file);
        if (error) return error;
        error = kernel_file_stat(file, &st);
        if (!error) {
            int describe = kernel_files_describe_file_mount(files, guest_file_resource(file), fullpath, sizeof(fullpath), &mount);
            if (describe) {
                mount = darwin_file_mount(files, guest_file_resource(file));
                strcpy(fullpath, pathname);
            }
        }
    } else {
        unsigned stat_flags = (args[4] & NOFOLLOW) ? KERNEL_AT_SYMLINK_NOFOLLOW : 0;
        // Only volume attributes need an open resource. Keep the name
        // and the metadata from the same walk, including FSOPT_NOFOLLOW.
        int need_path = dir || (cmn & (DARWIN_CMN_FULLPATH | DARWIN_CMN_NAME));
        error = kernel_files_stat_named(files, KERNEL_AT_FDCWD, pathname, stat_flags, &st, &mount,
                                        need_path ? fullpath : NULL, sizeof(fullpath));
    }
    if (!error) {
        darwin_volume_identity(&st, mount);
        error = darwin_pack_attrlist(task, files, darwin, memory, file, pathname, &st, fullpath, mount,
                                     cmn, vol, dir, request.file, args[2], (size_t)args[3], args[4]);
    }
    if (file) guest_file_release(file);
    return error;
}

static int64_t darwin_getattrlistbulk(KernelTask *task, const GuestMemory *memory, const uint64_t args[8]) {
    enum { BITMAP_COUNT = 5, PACK_INVAL_ATTRS = 8, ATTR_CMN_EXTENDED = 0x20 };
    const uint32_t fast_cmn = DARWIN_CMN_NAME | DARWIN_CMN_DEVID | DARWIN_CMN_FSID |
                              DARWIN_CMN_OBJTYPE | DARWIN_CMN_FILEID | DARWIN_CMN_RETURNED_ATTRS;
    const uint32_t stat_cmn = DARWIN_CMN_OBJTAG | DARWIN_CMN_OBJID | DARWIN_CMN_OBJPERMANENTID |
                              DARWIN_CMN_CRTIME | DARWIN_CMN_MODTIME | DARWIN_CMN_CHGTIME |
                              DARWIN_CMN_ACCTIME | DARWIN_CMN_OWNERID | DARWIN_CMN_GRPID |
                              DARWIN_CMN_ACCESSMASK | DARWIN_CMN_FLAGS | DARWIN_CMN_USERACCESS;
    const uint32_t supported_cmn = fast_cmn | stat_cmn;
    const uint32_t supported_dir = DARWIN_DIR_LINKCOUNT | DARWIN_DIR_MOUNTSTATUS |
                                   DARWIN_DIR_ALLOCSIZE | DARWIN_DIR_IOBLOCKSIZE | DARWIN_DIR_DATALENGTH;
    const uint32_t supported_file = DARWIN_FILE_LINKCOUNT | DARWIN_FILE_TOTALSIZE |
                                    DARWIN_FILE_ALLOCSIZE | DARWIN_FILE_IOBLOCKSIZE |
                                    DARWIN_FILE_DEVTYPE | DARWIN_FILE_DATALENGTH |
                                    DARWIN_FILE_DATAALLOCSIZE | DARWIN_FILE_RSRCLENGTH |
                                    DARWIN_FILE_RSRCALLOCSIZE;
    DarwinAttrList request;
    if (guest_copy_in(memory, args[1], &request, sizeof(request))) return -LINUX_EFAULT;
    if (request.count != BITMAP_COUNT || request.reserved || !(request.common & DARWIN_CMN_RETURNED_ATTRS))
        return -LINUX_EINVAL;
    if (request.volume) return -LINUX_EINVAL;
    int pack_inval = (args[4] & PACK_INVAL_ATTRS) != 0;
    int ext_cmn = (args[4] & ATTR_CMN_EXTENDED) != 0;
    if (!ext_cmn && request.fork) return -LINUX_EINVAL;
    if (pack_inval && ((request.common & ~(supported_cmn | DARWIN_CMN_ERROR)) ||
                       (request.directory & ~supported_dir) ||
                       (request.file & ~supported_file) ||
                       request.fork))
        return -LINUX_EOPNOTSUPP;
    size_t capacity = (size_t)args[3];
    if (!capacity || args[2] > UINT64_MAX - capacity) return -LINUX_EINVAL;
    int dirfd = (int)args[0];
    GuestFileDescription *file = guest_fd_acquire(task->process->files->table, dirfd);
    if (!file) return -LINUX_EBADF;
    const GuestFdResource *resource = guest_file_resource(file);
    int64_t result = -LINUX_ENOTDIR;
    if (resource->ops && resource->ops->getdents && resource->ops->lseek) {
        uint32_t cmn = request.common & supported_cmn;
        uint32_t dir_req = request.directory & supported_dir;
        uint32_t file_req = request.file & supported_file;
        int want_error = (request.common & DARWIN_CMN_ERROR) != 0;
        int need_stat = ((cmn & stat_cmn) || dir_req || file_req) != 0;
        // Even a mount point describes the directory entry on this volume.
        // Resolve the open directory once, before taking the position lock.
        uint8_t device[12];
        size_t device_size = 0;
        const KernelMount *dir_mount = NULL;
        uint32_t objtag_val = 26u; // VT_APFS
        if (cmn & (DARWIN_CMN_DEVID | DARWIN_CMN_FSID | DARWIN_CMN_OBJTAG)) {
            KernelStat st = {0};
            KernelNodeId id;
            if (kernel_overlayfs_directory_id(resource, &id)) st.dev = id.dev;
            else if (kernel_file_stat(file, &st)) cmn &= ~(DARWIN_CMN_DEVID | DARWIN_CMN_FSID);
            dir_mount = darwin_file_mount(task->process->files, resource);
            if (!dir_mount && (!st.dev || (cmn & (DARWIN_CMN_FSID | DARWIN_CMN_OBJTAG)))) {
                char path[DARWIN_PATH_MAX];
                if (kernel_files_describe_file_mount(task->process->files, resource, path, sizeof(path), &dir_mount))
                    cmn &= ~DARWIN_CMN_FSID;
            }
            darwin_volume_identity(&st, dir_mount);
            if (!st.dev) cmn &= ~(DARWIN_CMN_DEVID | DARWIN_CMN_FSID);
            device_size = darwin_pack_device(device, cmn, (uint32_t)st.dev, dir_mount);
            const char *on = dir_mount ? dir_mount->prefix : "/";
            objtag_val = darwin_mount_type(dir_mount, on) == 22u ? 26u : 0u;
        }
        guest_file_position_lock(file);
        int64_t last_off = resource->ops->lseek(resource->metadata, 0, 1);
        if (last_off < 0) {
            result = last_off;
        } else {
            uint8_t raw[8192];
            size_t written = 0;
            int64_t count = 0;
            int err = 0;
            while (!err) {
                int64_t nread = kernel_overlayfs_volume_dirents(resource, raw, sizeof(raw));
                if (nread < 0) {
                    err = (int)nread;
                    break;
                }
                if (nread == 0) break;
                int full = 0;
                for (int64_t at = 0; at < nread;) {
                    uint64_t d_ino = 0;
                    int64_t d_off = 0;
                    uint16_t d_reclen = 0;
                    memcpy(&d_ino, raw + at, 8);
                    memcpy(&d_off, raw + at + 8, 8);
                    memcpy(&d_reclen, raw + at + 16, 2);
                    uint8_t d_type = raw[at + 18];
                    const char *name = (const char *)(raw + at + 19);
                    at += d_reclen;
                    if (!strcmp(name, ".") || !strcmp(name, "..")) {
                        last_off = d_off;
                        continue;
                    }
                    KernelStat st = {0};
                    int have_stat = 0;
                    int stat_err = 0;
                    if (need_stat) {
                        size_t namelen = strlen(name);
                        if (namelen < KERNEL_PATH_MAX) {
                            char child[KERNEL_PATH_MAX];
                            memcpy(child, name, namelen + 1);
                            stat_err = kernel_files_stat_named(task->process->files, dirfd, child,
                                                               KERNEL_AT_SYMLINK_NOFOLLOW, &st, NULL, NULL, 0);
                            if (!stat_err) have_stat = 1;
                        } else {
                            stat_err = -LINUX_ENAMETOOLONG;
                        }
                        if (!have_stat && !want_error) {
                            last_off = d_off;
                            continue;
                        }
                    }
                    int is_dir = have_stat ? ((st.mode & KERNEL_S_IFMT) == KERNEL_S_IFDIR) : (d_type == 4);
                    uint32_t entry_cmn = have_stat || !need_stat
                                             ? cmn
                                             : ((cmn & (DARWIN_CMN_NAME | DARWIN_CMN_RETURNED_ATTRS)) | DARWIN_CMN_ERROR);
                    uint32_t entry_dir = (have_stat && is_dir) ? dir_req : 0;
                    uint32_t entry_file = (have_stat && !is_dir) ? file_req : 0;
                    uint32_t pack_cmn = pack_inval ? cmn : entry_cmn;
                    uint32_t pack_dir = pack_inval ? dir_req : entry_dir;
                    uint32_t pack_file = pack_inval ? file_req : entry_file;

                    uint8_t entry[768] = {0};
                    size_t pos = 4;
                    uint32_t ret_attrs[5] = {entry_cmn, 0, entry_dir, entry_file, 0};
                    memcpy(entry + pos, ret_attrs, sizeof(ret_attrs));
                    pos += sizeof(ret_attrs);
                    if ((entry_cmn & DARWIN_CMN_ERROR) || (pack_inval && want_error)) {
                        uint32_t ecode = stat_err ? (uint32_t)(-stat_err) : 0u;
                        memcpy(entry + pos, &ecode, sizeof(ecode));
                        pos += sizeof(ecode);
                    }
                    size_t name_ref_pos = 0;
                    if (pack_cmn & DARWIN_CMN_NAME) {
                        name_ref_pos = pos;
                        pos += 8;
                    }
                    if (pack_cmn & (DARWIN_CMN_DEVID | DARWIN_CMN_FSID)) {
                        memcpy(entry + pos, device, device_size);
                        pos += device_size;
                    }
                    if (pack_cmn & DARWIN_CMN_OBJTYPE) {
                        uint32_t objtype = 0;
                        if (have_stat) {
                            static const uint8_t vtypes[16] = {
                                [010] = 1, [004] = 2, [006] = 3, [002] = 4, [012] = 5, [014] = 6, [001] = 7,
                            };
                            objtype = vtypes[(st.mode >> 12) & 017];
                        } else {
                            switch (d_type) {
                            case 8: objtype = 1; break;  // DT_REG -> VREG
                            case 4: objtype = 2; break;  // DT_DIR -> VDIR
                            case 6: objtype = 3; break;  // DT_BLK -> VBLK
                            case 2: objtype = 4; break;  // DT_CHR -> VCHR
                            case 10: objtype = 5; break; // DT_LNK -> VLNK
                            case 12: objtype = 6; break; // DT_SOCK -> VSOCK
                            case 1: objtype = 7; break;  // DT_FIFO -> VFIFO
                            default: break;
                            }
                        }
                        memcpy(entry + pos, &objtype, sizeof(objtype));
                        pos += sizeof(objtype);
                    }
                    if (pack_cmn & DARWIN_CMN_OBJTAG) {
                        memcpy(entry + pos, &objtag_val, sizeof(objtag_val));
                        pos += sizeof(objtag_val);
                    }
                    uint64_t ino_val = have_stat ? st.ino : d_ino;
                    if (pack_cmn & DARWIN_CMN_OBJID) {
                        uint32_t objid[2] = {(uint32_t)ino_val, (uint32_t)(ino_val >> 32)};
                        memcpy(entry + pos, objid, sizeof(objid));
                        pos += sizeof(objid);
                    }
                    if (pack_cmn & DARWIN_CMN_OBJPERMANENTID) {
                        uint32_t objid[2] = {(uint32_t)ino_val, (uint32_t)(ino_val >> 32)};
                        memcpy(entry + pos, objid, sizeof(objid));
                        pos += sizeof(objid);
                    }
                    if (pack_cmn & DARWIN_CMN_CRTIME) {
                        DarwinTimespec ts = {st.btime.sec, st.btime.nsec};
                        memcpy(entry + pos, &ts, sizeof(ts));
                        pos += sizeof(ts);
                    }
                    if (pack_cmn & DARWIN_CMN_MODTIME) {
                        DarwinTimespec ts = {st.mtime.sec, st.mtime.nsec};
                        memcpy(entry + pos, &ts, sizeof(ts));
                        pos += sizeof(ts);
                    }
                    if (pack_cmn & DARWIN_CMN_CHGTIME) {
                        DarwinTimespec ts = {st.ctime.sec, st.ctime.nsec};
                        memcpy(entry + pos, &ts, sizeof(ts));
                        pos += sizeof(ts);
                    }
                    if (pack_cmn & DARWIN_CMN_ACCTIME) {
                        DarwinTimespec ts = {st.atime.sec, st.atime.nsec};
                        memcpy(entry + pos, &ts, sizeof(ts));
                        pos += sizeof(ts);
                    }
                    if (pack_cmn & DARWIN_CMN_OWNERID) {
                        uint32_t uid = st.uid;
                        memcpy(entry + pos, &uid, sizeof(uid));
                        pos += sizeof(uid);
                    }
                    if (pack_cmn & DARWIN_CMN_GRPID) {
                        uint32_t gid = st.gid;
                        memcpy(entry + pos, &gid, sizeof(gid));
                        pos += sizeof(gid);
                    }
                    if (pack_cmn & DARWIN_CMN_ACCESSMASK) {
                        uint32_t mode = st.mode;
                        memcpy(entry + pos, &mode, sizeof(mode));
                        pos += sizeof(mode);
                    }
                    if (pack_cmn & DARWIN_CMN_FLAGS) {
                        uint32_t flags = darwin_directory_flags(st.file_flags);
                        memcpy(entry + pos, &flags, sizeof(flags));
                        pos += sizeof(flags);
                    }
                    if (pack_cmn & DARWIN_CMN_USERACCESS) {
                        uint32_t ua = have_stat ? darwin_user_access(task, &st) : 0u;
                        memcpy(entry + pos, &ua, sizeof(ua));
                        pos += sizeof(ua);
                    }
                    if (pack_cmn & DARWIN_CMN_FILEID) {
                        memcpy(entry + pos, &ino_val, sizeof(ino_val));
                        pos += sizeof(ino_val);
                    }
                    if (pack_dir) {
                        if (pack_dir & DARWIN_DIR_LINKCOUNT) {
                            uint32_t v = is_dir ? (uint32_t)st.nlink : 0u;
                            memcpy(entry + pos, &v, sizeof(v));
                            pos += sizeof(v);
                        }
                        if (pack_dir & DARWIN_DIR_MOUNTSTATUS) {
                            uint32_t v = 0u;
                            memcpy(entry + pos, &v, sizeof(v));
                            pos += sizeof(v);
                        }
                        if (pack_dir & DARWIN_DIR_ALLOCSIZE) {
                            int64_t v = is_dir ? (int64_t)st.blocks * 512 : 0;
                            memcpy(entry + pos, &v, sizeof(v));
                            pos += sizeof(v);
                        }
                        if (pack_dir & DARWIN_DIR_IOBLOCKSIZE) {
                            uint32_t v = is_dir ? (st.blksize > 0 ? (uint32_t)st.blksize : 4096u) : 0u;
                            memcpy(entry + pos, &v, sizeof(v));
                            pos += sizeof(v);
                        }
                        if (pack_dir & DARWIN_DIR_DATALENGTH) {
                            int64_t v = is_dir ? st.size : 0;
                            memcpy(entry + pos, &v, sizeof(v));
                            pos += sizeof(v);
                        }
                    }
                    if (pack_file) {
                        if (pack_file & DARWIN_FILE_LINKCOUNT) {
                            uint32_t v = !is_dir ? (uint32_t)st.nlink : 0u;
                            memcpy(entry + pos, &v, sizeof(v));
                            pos += sizeof(v);
                        }
                        if (pack_file & DARWIN_FILE_TOTALSIZE) {
                            int64_t v = !is_dir ? st.size : 0;
                            memcpy(entry + pos, &v, sizeof(v));
                            pos += sizeof(v);
                        }
                        if (pack_file & DARWIN_FILE_ALLOCSIZE) {
                            int64_t v = !is_dir ? (int64_t)st.blocks * 512 : 0;
                            memcpy(entry + pos, &v, sizeof(v));
                            pos += sizeof(v);
                        }
                        if (pack_file & DARWIN_FILE_IOBLOCKSIZE) {
                            uint32_t v = !is_dir ? (st.blksize > 0 ? (uint32_t)st.blksize : 4096u) : 0u;
                            memcpy(entry + pos, &v, sizeof(v));
                            pos += sizeof(v);
                        }
                        if (pack_file & DARWIN_FILE_DEVTYPE) {
                            uint32_t v = !is_dir ? (uint32_t)st.rdev : 0u;
                            memcpy(entry + pos, &v, sizeof(v));
                            pos += sizeof(v);
                        }
                        if (pack_file & DARWIN_FILE_DATALENGTH) {
                            int64_t v = !is_dir ? st.size : 0;
                            memcpy(entry + pos, &v, sizeof(v));
                            pos += sizeof(v);
                        }
                        if (pack_file & DARWIN_FILE_DATAALLOCSIZE) {
                            int64_t v = !is_dir ? (int64_t)st.blocks * 512 : 0;
                            memcpy(entry + pos, &v, sizeof(v));
                            pos += sizeof(v);
                        }
                        if (pack_file & DARWIN_FILE_RSRCLENGTH) {
                            int64_t v = 0;
                            memcpy(entry + pos, &v, sizeof(v));
                            pos += sizeof(v);
                        }
                        if (pack_file & DARWIN_FILE_RSRCALLOCSIZE) {
                            int64_t v = 0;
                            memcpy(entry + pos, &v, sizeof(v));
                            pos += sizeof(v);
                        }
                    }
                    if (pack_cmn & DARWIN_CMN_NAME) {
                        uint32_t nlen = (uint32_t)strlen(name) + 1;
                        if (pos + nlen + 8 > sizeof(entry)) {
                            last_off = d_off;
                            continue;
                        }
                        int32_t off = (int32_t)(pos - name_ref_pos);
                        memcpy(entry + name_ref_pos, &off, sizeof(off));
                        memcpy(entry + name_ref_pos + 4, &nlen, sizeof(nlen));
                        memcpy(entry + pos, name, nlen);
                        pos += (nlen + 3u) & ~3u;
                    }
                    pos = (pos + 7u) & ~7u;
                    if (written + pos > capacity) {
                        if (count == 0) err = -LINUX_ERANGE;
                        resource->ops->lseek(resource->metadata, last_off, 0);
                        full = 1;
                        break;
                    }
                    uint32_t elen = (uint32_t)pos;
                    memcpy(entry, &elen, sizeof(elen));
                    if (guest_copy_out(memory, args[2] + written, entry, pos)) {
                        err = -LINUX_EFAULT;
                        break;
                    }
                    written += pos;
                    ++count;
                    last_off = d_off;
                }
                if (full || count > 0) break;
            }
            result = err ? err : count;
        }
        guest_file_position_unlock(file);
    }
    guest_file_release(file);
    return result;
}

static int darwin_fgetattrlist(KernelTask *task, const DarwinHost *darwin, const GuestMemory *memory,
                              const uint64_t args[8]) {
    enum { BITMAP_COUNT = 5, NOFOLLOW = 1, REPORT_FULLSIZE = 4, PACK_INVAL_ATTRS = 8,
           RETURN_REALDEV = 0x200, NOFOLLOW_ANY = 0x800 };
    DarwinAttrList request;
    if (guest_copy_in(memory, args[1], &request, sizeof(request))) return -LINUX_EFAULT;
    if (request.count != BITMAP_COUNT || request.reserved) return -LINUX_EINVAL;
    if (args[4] & ~(uint64_t)(NOFOLLOW | REPORT_FULLSIZE | PACK_INVAL_ATTRS |
                              DARWIN_FSOPT_ATTR_CMN_EXTENDED | RETURN_REALDEV | NOFOLLOW_ANY))
        return -LINUX_EOPNOTSUPP;
    if (args[3] < sizeof(uint32_t)) return -LINUX_ERANGE;
    GuestFileDescription *file = guest_fd_acquire((task->process->files ? task->process->files->table : NULL), (int)args[0]);
    if (!file) return -LINUX_EBADF;

    const int extended = !request.common && !request.volume && !request.directory && !request.file &&
                         request.fork == DARWIN_ATTR_CMNEXT_EXT_FLAGS &&
                         (args[4] & DARWIN_FSOPT_ATTR_CMN_EXTENDED);
    int error;
    if (extended) {
        DarwinFileVolume volume = {0};
        error = darwin && darwin->file_volume ? darwin->file_volume(guest_file_resource(file), &volume) : -LINUX_EOPNOTSUPP;
        if (error == -LINUX_EOPNOTSUPP) error = 0;
        if (!error) {
            uint32_t reply[3] = {0};
            const size_t copied = args[3] < sizeof(reply) ? (size_t)args[3] : sizeof(reply);
            reply[0] = (uint32_t)(args[4] & REPORT_FULLSIZE ? sizeof(reply) : copied);
            memcpy(reply + 1, &volume.extended_flags, sizeof(volume.extended_flags));
            error = guest_copy_out(memory, args[2], reply, copied);
        }
        guest_file_release(file);
        return error;
    }

    error = darwin_select_attributes(&request, args[4]);
    if (error) {
        guest_file_release(file);
        return error;
    }
    const uint32_t cmn = request.common, vol = request.volume, dir = request.directory;
    KernelStat st = {0};
    char fullpath[DARWIN_PATH_MAX] = {0};
    const KernelMount *mount = NULL;
    // Copy-up keeps an open directory's backing identity. Attribute
    // queries for mutable fields (permissions, times, flags) still stat it.
    const uint32_t identity = DARWIN_CMN_DEVID | DARWIN_CMN_FSID | DARWIN_CMN_OBJTYPE | DARWIN_CMN_OBJID |
                              DARWIN_CMN_FILEID | DARWIN_CMN_NAME | DARWIN_CMN_FULLPATH | DARWIN_CMN_RETURNED_ATTRS;
    KernelNodeId id;
    if (!(cmn & ~identity) && kernel_overlayfs_directory_id(guest_file_resource(file), &id)) {
        st = (KernelStat){.dev = id.dev, .ino = id.ino, .mode = KERNEL_S_IFDIR};
    } else {
        error = kernel_file_stat(file, &st);
    }
    // Generated files may only supply owns(), while tmpfs has describe_file().
    if (!error && (!st.dev || (cmn & DARWIN_CMN_FSID)))
        mount = darwin_file_mount(task->process->files, guest_file_resource(file));
    if (!error && (vol || dir || (cmn & (DARWIN_CMN_NAME | DARWIN_CMN_FULLPATH)) ||
                   (!mount && (cmn & DARWIN_CMN_FSID)))) {
        int describe = kernel_files_describe_file_mount(task->process->files, guest_file_resource(file),
                                                        fullpath, sizeof(fullpath), &mount);
        if (describe && dir && (st.mode & KERNEL_S_IFMT) == KERNEL_S_IFDIR) error = describe;
        else if (describe) {
            fullpath[0] = '/';
            fullpath[1] = '\0';
        }
    }
    if (!error) {
        darwin_volume_identity(&st, mount);
        error = darwin_pack_attrlist(task, task->process->files, darwin, memory, file, NULL, &st, fullpath, mount,
                                     cmn, vol, dir, request.file, args[2], (size_t)args[3], args[4]);
    }
    guest_file_release(file);
    return error;
}

static int darwin_shm(KernelTask *task, const uint64_t args[8], int unlink) {
    enum { SHM_NAME_MAX = 31 };
    const GuestMemory *memory = task->process->memory;
    char name[SHM_NAME_MAX + 1];
    int error = guest_copy_string(memory, args[0], name, sizeof(name));
    if (error) return unlink && error == -LINUX_ENAMETOOLONG ? -LINUX_EINVAL : error;
    if (!*name) return -LINUX_EINVAL;
    KernelFiles *files = task->process->files;
    if (!files || !files->darwin_shm) return -LINUX_ENOSYS;
    KernelTmpFs *shm = files->darwin_shm;
    if (!shm->store) {
        error = kernel_tmpfs_attach(shm, task->process->instance, KERNEL_TMPFS_DARWIN_SHM);
        if (error) return error;
        shm->track_regular_opens = 1;
    }
    if (unlink) return kernel_tmpfs_darwin_shm_unlink(shm, name);
    uint64_t flags;
    error = darwin_open_flags(args[1], &flags);
    if (error) return error;
    const uint64_t supported = KOPEN_ACCMODE | KOPEN_CREAT | KOPEN_EXCL | KOPEN_TRUNC |
                               KOPEN_CLOEXEC | KOPEN_NONBLOCK | KOPEN_APPEND;
    if ((flags & ~supported) || (flags & KOPEN_ACCMODE) == KOPEN_ACCMODE) return -LINUX_EINVAL;
    return kernel_tmpfs_darwin_shm_open(shm, files->table, name, flags, (uint32_t)args[2]);
}

static int64_t darwin_mmap(KernelTask *task, GuestSyscall *call) {
    const GuestMemory *memory = task->process->memory;
    const uint64_t flags = call->args[3];
    if (flags & ~(uint64_t)(DARWIN_MAP_SHARED | DARWIN_MAP_PRIVATE | DARWIN_MAP_FIXED | DARWIN_MAP_NORESERVE |
                            DARWIN_MAP_NOEXTEND | DARWIN_MAP_HASSEMAPHORE | DARWIN_MAP_NOCACHE | DARWIN_MAP_JIT |
                            DARWIN_MAP_ANON | DARWIN_MAP_RESILIENT_CODESIGN | DARWIN_MAP_RESILIENT_MEDIA |
                            DARWIN_MAP_TRANSLATED_ALLOW_EXECUTE | DARWIN_MAP_UNIX03 | DARWIN_MAP_TPRO))
        return -LINUX_EINVAL;
    if (flags & DARWIN_MAP_JIT) {
        int access = kernel_ptable_check_darwin_sandbox(kernel_cred_table(task->process), task->process->pid,
                                                       kernel_getpid(task), -1, DARWIN_SANDBOX_DYNAMIC_CODE_GENERATION,
                                                       DARWIN_SANDBOX_NO_FILTER, "", NULL);
        if (access && access != -LINUX_ENOSYS) return -LINUX_EINVAL;
    }
    if ((flags & DARWIN_MAP_RESILIENT_CODESIGN) && (call->args[2] & 4)) return -LINUX_EPERM;
    const uint64_t mask = memory->page_size - 1;
    const uint64_t length = call->args[1];
    if (!length || length > SIZE_MAX - mask) return -LINUX_EINVAL;
    if ((flags & DARWIN_MAP_FIXED) && (!call->args[0] || (call->args[0] & mask)))
        return -LINUX_EINVAL;
    if (flags & DARWIN_MAP_TPRO) call->args[2] |= 2; // Shadow virtualizes APRR_EL0; keep TPRO segments writable
    call->args[3] = (flags & (DARWIN_MAP_SHARED | DARWIN_MAP_PRIVATE | DARWIN_MAP_FIXED)) |
                    ((flags & DARWIN_MAP_ANON) ? LINUX_MAP_ANONYMOUS : 0);
    call->number = 222;
    int64_t result = kernel_darwin_linux_syscall(task, call).value;
    call->number = 0;
    return result;
}

static int64_t darwin_xattr(KernelTask *task, const GuestMemory *memory, const uint64_t args[8],
                            KernelFileCall operation, int fd_form) {
    enum { NOFOLLOW = 1, CREATE = 2, REPLACE = 4 };
    if (!task->process->files) return -LINUX_ENOSYS;
    int remove = operation == KFILE_REMOVEXATTR;
    uint64_t options = args[remove ? 2 : 5];
    uint64_t supported = fd_form ? 0 : NOFOLLOW;
    if (operation == KFILE_SETXATTR) supported |= CREATE | REPLACE;
    if ((!remove && args[4]) || (options & ~supported)) return -LINUX_EOPNOTSUPP;
    if ((options & (CREATE | REPLACE)) == (CREATE | REPLACE)) return -LINUX_EINVAL;
    uint64_t form = fd_form ? KFILE_XATTR_FD : (options & NOFOLLOW) ? KFILE_XATTR_LINK : KFILE_XATTR_PATH;
    uint64_t request[6] = {args[0], args[1], remove ? 0 : args[2], remove ? 0 : args[3],
                           (options & (CREATE | REPLACE)) >> 1, form};
    return kernel_files_operation(task->process->files, memory, operation, request);
}

// Darwin accepts an unaligned start and reports holes as nonresident. As in mm_mincore,
// mapped guest pages count as resident regardless of their current access permissions.
static int darwin_mincore(const GuestMemory *memory, uint64_t address, uint64_t length, uint64_t vector) {
    enum { INCORE = 1, ANONYMOUS = 0x80 };
    if (!length) return 0;
    if (!guest_user_range((GuestAddress){address}, length)) return -LINUX_EINVAL;
    uint64_t page = memory->page_size, mask = page - 1;
    uint64_t start = address & ~mask, end = (address + length + mask) & ~mask;
    uint64_t count = (end - start) / page;
    if (count > SIZE_MAX || guest_memory_prefix(memory, (GuestAddress){vector}, (size_t)count, GUEST_WRITE) != count)
        return -LINUX_EFAULT;

    // Fill by region so a large sparse query needs only one pass over the guest mappings.
    guest_memory_fill(memory, vector, ANONYMOUS, (size_t)count);
    for (size_t i = 0; i <= memory->region_count; ++i) {
        const GuestRegion *region = i == memory->region_count ? &memory->stack : guest_region_at(memory, i);
        uint64_t lo = region->start.value, hi = lo + region->size;
        if (!region->size || hi <= start || lo >= end) continue;
        uint64_t first = lo > start ? (lo - start) / page : 0;
        uint64_t limit = hi < end ? (hi - start + mask) / page : count;
        int flags = INCORE;
        if (region == &memory->stack || (region->permissions & GUEST_ANONYMOUS)) flags |= ANONYMOUS;
        guest_memory_fill(memory, vector + first, flags, (size_t)(limit - first));
    }
    return 0;
}

static int darwin_madvise(const GuestMemory *memory, uint64_t address, uint64_t length, int advice) {
    enum { ZERO_WIRED_PAGES = 6, FREE_REUSABLE = 7, CAN_REUSE = 9, PAGEOUT = 10, MADV_ZERO = 11 };
    // The supported advice only affects reclamation and paging. Keeping the pages
    // resident is valid and preserves the bytes backing the engine's translated code.
    if (advice == MADV_ZERO) {
        if (!length) return 0;
        // Reporting ENOTSUP forces xzone_malloc's calloc path to explicitly zero pages rather than
        // assuming the kernel zeroed them on reuse.
        return -LINUX_EOPNOTSUPP;
    }
    if (advice == ZERO_WIRED_PAGES || advice == PAGEOUT) return -LINUX_EOPNOTSUPP;
    if (advice < 0 || advice > CAN_REUSE) return -LINUX_EINVAL;
    if (!guest_user_range((GuestAddress){address}, length)) return -LINUX_EINVAL;
    if (!length) return 0;

    const uint64_t mask = memory->page_size - 1;
    GuestAddress start = {address & ~mask};
    uint64_t end = (address + length + mask) & ~mask;
    uint64_t size = end - start.value;
    if (size > SIZE_MAX || !guest_user_range(start, size) ||
        guest_memory_prefix(memory, start, (size_t)size, 0) != size) return -LINUX_EINVAL;
    if (advice == FREE_REUSABLE &&
        guest_memory_prefix(memory, start, (size_t)size, GUEST_WRITE) != size) return -LINUX_EPERM;
    return 0;
}

static int darwin_map_shared_cache(KernelTask *task, const DarwinHost *darwin,
                                   const uint64_t args[6]) {
    enum { MAX_FILES = 64 };
    GuestMemory *memory = task->process->memory;
    uint64_t *base = &task->process->darwin.shared_cache_base;
    if (*base) return -LINUX_EEXIST;
    if (!args[0] || args[0] > MAX_FILES || args[2] < args[0] || args[2] > DARWIN_CACHE_MAX_MAPPINGS ||
        !guest_user_range((GuestAddress){args[1]}, args[0] * sizeof(CacheFile)) ||
        !guest_user_range((GuestAddress){args[3]}, args[2] * sizeof(CacheMapping))) return -LINUX_EINVAL;

    // Validate and then map the same descriptor list, even if another thread writes to the
    // guest's array. A shared cache requests executable access to every file that backs it.
    CacheFile files[MAX_FILES];
    size_t file_count = (size_t)args[0];
    if (guest_copy_in(memory, args[1], files, file_count * sizeof(*files))) return -LINUX_EFAULT;
    for (size_t i = 0; i < file_count; ++i) {
        if (files[i].fd == -1) continue; // inline data, never an executable cache segment
        int error = kernel_files_check_exec_map(task->process->files, files[i].fd);
        if (error) return error;
    }
    int protected_code = 0;
    int check_code = task->process->darwin.platform_code != DARWIN_PLATFORM_CODE_UNKNOWN;
    int result = darwin->map_shared_cache(memory, files, file_count, args[3], (size_t)args[2], base,
                                          check_code ? &protected_code : NULL);
    if (!result && check_code)
        kernel_darwin_set_platform_code(task->process,
            protected_code ? DARWIN_PLATFORM_CODE_VERIFIED : DARWIN_PLATFORM_CODE_UNKNOWN);
    return result;
}

// Direct Darwin calls enter without the BSD syscall locks. Protect the
// region table through validation and copy, outside the ABI lock and any
// host work. A sibling can replace it by changing even an unrelated page.
static int darwin_copy_out_mm_read(KernelTask *task, uint64_t address, const void *data, size_t size) {
    kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
    int error = guest_copy_out(task->process->memory, address, data, size);
    kernel_lock_release(task);
    return error;
}

static int64_t darwin_entropy(KernelTask *task, const DarwinHost *darwin, uint64_t address, uint64_t count) {
    unsigned char bytes[256];
    if (count > sizeof(bytes)) return -LINUX_EIO;
    if (!darwin->entropy) return -LINUX_ENOSYS;
    darwin->entropy(bytes, (size_t)count);
    return darwin_copy_out_mm_read(task, address, bytes, (size_t)count);
}

static void darwin_audit_sync_initial_flag(DarwinAuditInfo *info) {
    enum { INITIAL_SESSION_ID = 100000, INITIAL_SESSION = 1 };
    if (info->session == INITIAL_SESSION_ID) info->flags |= INITIAL_SESSION;
    else info->flags &= ~(uint64_t)INITIAL_SESSION;
}

static DarwinAuditInfo darwin_audit_info(const KernelTask *task) {
    if (task->process->darwin_audit.session) return task->process->darwin_audit;
    enum { INITIAL_SESSION_ID = 100000, INITIAL_SESSION = 1, TERMINAL_IPV4 = 4 };
    // The experimental instance has one initial audit session. Its identity is the instance's
    // launch identity, shared through fork and exec and independent of POSIX session changes.
    DarwinAuditInfo info = {
        .uid = kernel_cred_guest_id(task, KERNEL_UID_MAP, kernel_identity()->uid),
        .session = INITIAL_SESSION_ID, .flags = INITIAL_SESSION, .terminal_type = TERMINAL_IPV4,
    };
    if (kernel_cred_guest_id(task, KERNEL_UID_MAP, kernel_task_cred(task)->euid) != 0)
        info.success_mask = info.failure_mask = UINT32_MAX;
    return info;
}

void kernel_darwin_initial_session(KernelTask *task, int32_t session) {
    if (session <= 0 || task->process->darwin_audit.session) return;
    DarwinAuditInfo info = darwin_audit_info(task);
    info.session = session;
    darwin_audit_sync_initial_flag(&info);
    task->process->darwin_audit = info;
}

static int darwin_set_audit_info(KernelTask *task, uint64_t address, uint64_t length) {
    const KernelCredentials *cred = kernel_task_cred(task);
    if (cred->euid || !kernel_cred_capable(cred, KERNEL_CAP_SYS_ADMIN))
        return -LINUX_EPERM;
    DarwinAuditInfo info;
    if (length != sizeof(info)) return -LINUX_EINVAL;
    if (guest_copy_in(task->process->memory, address, &info, sizeof(info))) return -LINUX_EFAULT;
    enum { AU_ASSIGN_ASID = -1, INITIAL_SESSION_ID = 100000, TERMINAL_IPV4 = 4, TERMINAL_IPV6 = 16 };
    int32_t current = darwin_audit_info(task).session;
    if ((info.session != current && info.session != AU_ASSIGN_ASID) ||
        (info.terminal_type != TERMINAL_IPV4 && info.terminal_type != TERMINAL_IPV6))
        return -LINUX_EINVAL;
    if (info.session == AU_ASSIGN_ASID) {
        if (kernel_getpid(task) == 1) {
            if (task->process->darwin_audit.session || task->process->darwin.audit_refs)
                return -LINUX_EOPNOTSUPP;
            info.session = current;
        } else {
            int32_t assigned = INITIAL_SESSION_ID + kernel_getpid(task);
            if (assigned == current) ++assigned;
            info.session = assigned;
        }
    }
    darwin_audit_sync_initial_flag(&info);
    task->process->darwin_audit = info;
    return 0;
}

static int darwin_translate_access_mode(KernelTask *task, uint64_t darwin_mode, int eaccess, uint64_t *out_mode) {
    enum {
        DARWIN_READ_OK = 1u << 9, DARWIN_WRITE_OK = 1u << 10, DARWIN_EXECUTE_OK = 1u << 11,
        DARWIN_DELETE_OK = 1u << 12, DARWIN_APPEND_OK = 1u << 13, DARWIN_RMFILE_OK = 1u << 14,
        DARWIN_RATTR_OK = 1u << 15, DARWIN_WATTR_OK = 1u << 16,
        DARWIN_REXT_OK = 1u << 17, DARWIN_WEXT_OK = 1u << 18,
        DARWIN_RPERM_OK = 1u << 19, DARWIN_WPERM_OK = 1u << 20, DARWIN_CHOWN_OK = 1u << 21,
        DARWIN_EXT_MASK = 0x003ffe00u,
    };
    if (darwin_mode & ~(uint64_t)(7u | DARWIN_EXT_MASK)) return -LINUX_EINVAL;
    if (darwin_mode & DARWIN_CHOWN_OK) {
        const KernelCredentials *cred = kernel_task_cred(task);
        uint32_t uid = eaccess ? cred->euid : cred->uid;
        if (uid != 0) return -LINUX_EACCES;
    }
    uint64_t mode = darwin_mode & 7u;
    if (darwin_mode & DARWIN_READ_OK) mode |= 4u;
    if (darwin_mode & (DARWIN_WRITE_OK | DARWIN_DELETE_OK | DARWIN_APPEND_OK | DARWIN_RMFILE_OK |
                       DARWIN_WATTR_OK | DARWIN_WEXT_OK | DARWIN_WPERM_OK))
        mode |= 2u;
    if (darwin_mode & DARWIN_EXECUTE_OK) mode |= 1u;
    // _RATTR_OK / _REXT_OK / _RPERM_OK succeed on any accessible existing path (F_OK).
    *out_mode = mode;
    return 0;
}

static int darwin_access_extended(KernelTask *task, const GuestMemory *memory, const uint64_t args[8]) {
    enum {
        ACCESSX_MAX_DESCRIPTORS = 100,
        ACCESSX_MAX_TABLESIZE = 16 * 1024,
        DARWIN_R_OK = 4, DARWIN_W_OK = 2, DARWIN_X_OK = 1,
        DARWIN_READ_OK = 1 << 9, DARWIN_WRITE_OK = 1 << 10, DARWIN_EXECUTE_OK = 1 << 11,
        DARWIN_DELETE_OK = 1 << 12, DARWIN_APPEND_OK = 1 << 13, DARWIN_RMFILE_OK = 1 << 14,
        DARWIN_WATTR_OK = 1 << 16, DARWIN_WEXT_OK = 1 << 18,
        DARWIN_WPERM_OK = 1 << 20, DARWIN_CHOWN_OK = 1 << 21,
    };
    typedef struct {
        uint32_t name_offset;
        int32_t flags;
        int32_t pad[2];
    } DarwinAccessxDescriptor;

    const uint64_t entries_va = args[0], results_va = args[2];
    const size_t size = (size_t)args[1];
    const uint32_t req_uid = (uint32_t)args[3];
    if (!entries_va || !results_va || size < sizeof(DarwinAccessxDescriptor) || size > ACCESSX_MAX_TABLESIZE)
        return -LINUX_EINVAL;
    const KernelCredentials *cred = kernel_task_cred(task);
    uint32_t check_uid = req_uid == UINT32_MAX ? cred->euid : req_uid;
    if (check_uid != cred->euid && cred->euid != 0) return -LINUX_EPERM;

    uint8_t *buf = malloc(size);
    if (!buf) return -LINUX_ENOMEM;
    if (guest_copy_in(memory, entries_va, buf, size)) {
        free(buf);
        return -LINUX_EFAULT;
    }
    DarwinAccessxDescriptor first;
    memcpy(&first, buf, sizeof(first));
    if (first.name_offset < sizeof(DarwinAccessxDescriptor) || first.name_offset >= size ||
        (first.name_offset % sizeof(DarwinAccessxDescriptor)) != 0) {
        free(buf);
        return -LINUX_EINVAL;
    }
    size_t count = first.name_offset / sizeof(DarwinAccessxDescriptor);
    if (!count || count > ACCESSX_MAX_DESCRIPTORS) {
        free(buf);
        return -LINUX_EINVAL;
    }

    int32_t results[ACCESSX_MAX_DESCRIPTORS];
    const char *cur_path = NULL;
    KernelFiles *files = task->process->files;
    for (size_t i = 0; i < count; ++i) {
        DarwinAccessxDescriptor desc;
        memcpy(&desc, buf + i * sizeof(desc), sizeof(desc));
        if (desc.name_offset != 0) {
            if (desc.name_offset < count * sizeof(desc) || desc.name_offset >= size ||
                !memchr(buf + desc.name_offset, 0, size - desc.name_offset)) {
                free(buf);
                return -LINUX_EINVAL;
            }
            cur_path = (const char *)(buf + desc.name_offset);
        }
        if (!cur_path || !*cur_path) {
            results[i] = darwin_abi_errno(LINUX_ENOENT);
            continue;
        }
        KernelPath path;
        KernelStat st = {0};
        int err = kernel_path_resolve_stat(files, KERNEL_AT_FDCWD, cur_path, KERNEL_PATH_FOLLOW, &path, &st);
        if (err) {
            results[i] = darwin_abi_errno(-err);
            continue;
        }
        if (!st.mode && path.mount->ops->stat)
            err = path.mount->ops->stat(path.mount->fs, path.node, path.rest, 0, &st);
        int rofs = path.mount && (path.mount->flags & KERNEL_MOUNT_READ_ONLY);
        char canonical[DARWIN_PATH_MAX] = "";
        int have_canon = !kernel_path_guest_name(&path, canonical, sizeof(canonical));
        const char *mnt_prefix = path.mount ? path.mount->prefix : "/";
        kernel_path_release(&path);
        if (err) {
            results[i] = darwin_abi_errno(-err);
            continue;
        }
        uint32_t mode = st.mode;
        int is_dir = (mode & KERNEL_S_IFMT) == KERNEL_S_IFDIR;
        uint32_t rwx;
        if (check_uid == 0) {
            rwx = 4u | 2u | ((is_dir || (mode & 0111u)) ? 1u : 0u);
        } else {
            uint32_t shift = (check_uid == st.uid) ? 6u : ((cred->egid == st.gid) ? 3u : 0u);
            rwx = (mode >> shift) & 7u;
        }
        uint32_t f = (uint32_t)desc.flags;
        int want_r = (f & (DARWIN_R_OK | DARWIN_READ_OK)) != 0;
        int want_w = (f & (DARWIN_W_OK | DARWIN_WRITE_OK | DARWIN_APPEND_OK | DARWIN_RMFILE_OK |
                           DARWIN_WATTR_OK | DARWIN_WEXT_OK | DARWIN_WPERM_OK | DARWIN_DELETE_OK)) != 0;
        int want_x = (f & (DARWIN_X_OK | DARWIN_EXECUTE_OK)) != 0;
        int want_chown = (f & DARWIN_CHOWN_OK) != 0;
        int denied = 0;
        if (want_w && rofs) denied = LINUX_EROFS;
        else if (want_chown && check_uid != 0) denied = LINUX_EPERM;
        else if ((want_r && !(rwx & 4u)) || (want_w && !(rwx & 2u)) || (want_x && !(rwx & 1u)))
            denied = LINUX_EACCES;
        if (!denied && have_canon && (want_r || want_w)) {
            const DarwinSandboxFile sfile = {.path = canonical, .mount_path = mnt_prefix, .mode = st.mode};
            uint32_t op = want_w ? KERNEL_DARWIN_SANDBOX_WRITE_DATA : KERNEL_DARWIN_SANDBOX_READ_DATA;
            int sb = kernel_ptable_darwin_sandbox_file(kernel_cred_table(task->process), task->process->pid, op, &sfile);
            if (sb > 0) denied = LINUX_EPERM;
            else if (sb < 0) denied = -sb;
        }
        results[i] = denied ? darwin_abi_errno(denied) : 0;
    }
    free(buf);
    if (guest_copy_out(memory, results_va, results, count * sizeof(int32_t)))
        return -LINUX_EFAULT;
    return 0;
}

static int darwin_thread_ids(KernelTask *task, int set, const uint64_t args[8]) {
    DarwinAbiThread *thread = &task->darwin;
    if (!set) {
        if (!thread->has_thread_ids) return -LINUX_ESRCH;
        uint32_t uid = kernel_cred_guest_id(task, KERNEL_UID_MAP, thread->thread_cred.uid);
        uint32_t gid = kernel_cred_guest_id(task, KERNEL_GID_MAP, thread->thread_cred.gid);
        const GuestMemory *memory = task->process->memory;
        return guest_copy_out(memory, args[0], &uid, sizeof(uid)) ||
               guest_copy_out(memory, args[1], &gid, sizeof(gid)) ? -LINUX_EFAULT : 0;
    }
    const uint32_t none = UINT32_MAX - 100; // KAUTH_UID_NONE
    if ((uint32_t)args[0] == none) {
        if (!thread->has_thread_ids) return -LINUX_EPERM;
        thread->has_thread_ids = 0;
        thread->thread_cred = (KernelCredentials){0};
        return 0;
    }
    if (thread->has_thread_ids) return -LINUX_EPERM;
    KernelCredentials cred = *kernel_task_cred(task);
    uint32_t root = kernel_cred_canonical_id(task, KERNEL_UID_MAP, 0);
    if (root == UINT32_MAX || cred.euid != root) return -LINUX_EPERM;
    uint32_t uid = kernel_cred_canonical_id(task, KERNEL_UID_MAP, (uint32_t)args[0]);
    uint32_t gid = kernel_cred_canonical_id(task, KERNEL_GID_MAP, (uint32_t)args[1]);
    if (uid == UINT32_MAX || gid == UINT32_MAX) return -LINUX_EINVAL;
    // Drop supplementary groups before dropping the ability to change them.
    int error = kernel_cred_setgroups(&cred, &gid, 1);
    if (!error) error = kernel_cred_setresgid(&cred, gid, gid, gid);
    if (!error) error = kernel_cred_setresuid(&cred, uid, uid, uid, root);
    if (error) return error;
    thread->thread_cred = cred;
    thread->has_thread_ids = 1;
    return 0;
}

static int darwin_set_effective_id(KernelTask *task, KernelIdType type, uint32_t id) {
    uint32_t wanted = kernel_cred_canonical_id(task, type, id);
    if (wanted == UINT32_MAX) return -LINUX_EINVAL;
    KernelCredentials cred = *kernel_task_cred(task);
    uint32_t root = kernel_cred_canonical_id(task, KERNEL_UID_MAP, 0);
    uint32_t real = type == KERNEL_UID_MAP ? cred.uid : cred.gid;
    uint32_t saved = type == KERNEL_UID_MAP ? cred.suid : cred.sgid;
    if (wanted != real && wanted != saved && cred.euid != root) return -LINUX_EPERM;
    int error = type == KERNEL_UID_MAP ? kernel_cred_setresuid(&cred, UINT32_MAX, wanted, UINT32_MAX, root) :
                                       kernel_cred_setresgid(&cred, UINT32_MAX, wanted, UINT32_MAX);
    if (error) return error;
    if (!memcmp(&cred, kernel_task_cred(task), sizeof(cred))) return 0;
    for (KernelTask *thread = task->process->tasks; thread; thread = thread->next_task) {
        kernel_cred_commit(thread, &cred);
        thread->secure_exec = 1;
    }
    return 0;
}

static int darwin_external_service_allowed(const KernelTask *task) {
    return !kernel_ptable_darwin_external_root(kernel_cred_table(task->process));
}

static DarwinAuditInfo darwin_audit_query(KernelTask *task, const DarwinHost *darwin) {
    enum { HEADLESS = 1, GRAPHICS = 2, HAS_GRAPHICS_ACCESS = 0x10 };
    DarwinAbiState *state = &task->process->darwin;
    DarwinAuditInfo info = darwin_audit_info(task);
    darwin_audit_sync_initial_flag(&info);
    if (!state->audit_graphics) {
        state->audit_graphics = HEADLESS;
        if (kernel_ptable_darwin_external_root(kernel_cred_table(task->process)) &&
            (getenv("ELFRUN_GRAPHICS") || getenv("ELFRUN_LAUNCHD_PLIST"))) {
            state->audit_graphics = GRAPHICS;
        } else if (darwin_external_service_allowed(task) && darwin->service_has_graphics &&
                   darwin->service_has_graphics()) {
            state->audit_graphics = GRAPHICS;
        }
    }
    if (state->audit_graphics == GRAPHICS) info.flags |= HAS_GRAPHICS_ACCESS;
    return info;
}

static int darwin_auditon(KernelTask *task, const DarwinHost *darwin, const uint64_t args[8]) {
    enum { GET_SESSION_INFO = 32, GET_SESSION_FLAGS = 39 };
    int access = kernel_ptable_darwin_sandbox_audit(kernel_cred_table(task->process), task->process->pid);
    if (access) return access > 0 ? -LINUX_EPERM : access;
    const GuestMemory *memory = task->process->memory;
    DarwinAuditInfo info = darwin_audit_query(task, darwin);
    switch (args[0]) {
    case GET_SESSION_INFO: {
        DarwinAuditInfo query;
        if (args[2] != sizeof(query)) return -LINUX_EINVAL;
        int error = guest_copy_in(memory, args[1], &query, sizeof(query));
        if (error) return error;
        if (query.session < 100000) return -LINUX_EINVAL;
        info.session = query.session;
        darwin_audit_sync_initial_flag(&info);
        return guest_copy_out(memory, args[1], &info, sizeof(info));
    }
    case GET_SESSION_FLAGS:
        if (args[2] != sizeof(info.flags)) return -LINUX_EINVAL;
        return guest_copy_out(memory, args[1], &info.flags, sizeof(info.flags));
    default:
        return -LINUX_ENOSYS;
    }
}

static uint32_t darwin_process_version(KernelProcessTable *table, int32_t pid) {
    KernelPidRecord record;
    if (table && !kernel_ptable_get(table, pid, &record)) return kernel_darwin_process_version(&record);
    return kernel_darwin_pid_version((uint32_t)pid);
}

static void darwin_audit_token(KernelTask *task, uint32_t token[8]) {
    DarwinAuditInfo info = darwin_audit_info(task);
    KernelProcessTable *table = kernel_cred_table(task->process);
    token[0] = info.uid;
    token[1] = (uint32_t)kernel_sys_getid(task, KERNEL_GETEUID);
    token[2] = (uint32_t)kernel_sys_getid(task, KERNEL_GETEGID);
    token[3] = (uint32_t)kernel_sys_getid(task, KERNEL_GETUID);
    token[4] = (uint32_t)kernel_sys_getid(task, KERNEL_GETGID);
    token[5] = (uint32_t)kernel_getpid(task);
    token[6] = (uint32_t)info.session;
    token[7] = darwin_process_version(table, task->process->pid);
}

static int darwin_csops(KernelTask *task, const uint64_t args[8], int audit) {
    enum {
        CS_OPS_STATUS = 0, CS_OPS_MARKINVALID = 1, CS_OPS_MARKHARD = 2, CS_OPS_MARKKILL = 3,
        CS_OPS_CDHASH = 5, CS_OPS_PIDOFFSET = 6, CS_OPS_ENTITLEMENTS_BLOB = 7,
        CS_OPS_MARKRESTRICT = 8, CS_OPS_SET_STATUS = 9, CS_OPS_IDENTITY = 11,
        CS_OPS_CLEARINSTALLER = 12, CS_OPS_CLEARPLATFORM = 13, CS_OPS_TEAMID = 14,
        CS_OPS_CLEAR_LV = 15, CS_OPS_DER_ENTITLEMENTS_BLOB = 16, CS_OPS_VALIDATION_CATEGORY = 17,
    };
    unsigned operation = (uint32_t)args[1];
    if (operation == CS_OPS_MARKINVALID || operation == CS_OPS_MARKHARD || operation == CS_OPS_MARKKILL ||
        operation == CS_OPS_MARKRESTRICT || operation == CS_OPS_SET_STATUS ||
        operation == CS_OPS_CLEARINSTALLER || operation == CS_OPS_CLEARPLATFORM || operation == CS_OPS_CLEAR_LV)
        return 0;
    if (operation != CS_OPS_STATUS && operation != CS_OPS_CDHASH && operation != CS_OPS_PIDOFFSET &&
        operation != CS_OPS_ENTITLEMENTS_BLOB && operation != CS_OPS_IDENTITY && operation != CS_OPS_TEAMID &&
        operation != CS_OPS_DER_ENTITLEMENTS_BLOB && operation != CS_OPS_VALIDATION_CATEGORY)
        return -LINUX_ENOSYS;
    int32_t pid = (int32_t)args[0];
    if (!pid) pid = kernel_getpid(task);
    const GuestMemory *memory = task->process->memory;
    uint32_t version = 0;
    if (audit) {
        uint32_t token[8];
        if (!args[4]) return -LINUX_EINVAL;
        if (guest_copy_in(memory, args[4], token, sizeof(token))) return -LINUX_EFAULT;
        if (token[5] != (uint32_t)pid || !token[7]) return -LINUX_ESRCH;
        version = token[7];
    }
    KernelProcessTable *table = kernel_cred_table(task->process);
    int32_t observer = task->process->pid;
    int is_entitlements = operation == CS_OPS_DER_ENTITLEMENTS_BLOB || operation == CS_OPS_ENTITLEMENTS_BLOB;
    int result = kernel_ptable_darwin_sandbox_codesign(table, observer, pid, is_entitlements);
    if (result) return result < 0 ? result : -LINUX_EPERM;
    if (operation == CS_OPS_STATUS || operation == CS_OPS_VALIDATION_CATEGORY) {
        uint32_t status = 0;
        result = kernel_ptable_darwin_signature(table, observer, pid, version, &status, NULL, KERNEL_DARWIN_SIGNING_METADATA);
        if (result || !args[2]) return result;
        if (operation == CS_OPS_VALIDATION_CATEGORY) {
            uint32_t cat = (status & 0x04000000u) ? 1u : 0u; // CS_VALIDATION_CATEGORY_PLATFORM
            if (args[3] < sizeof(cat)) return -LINUX_ERANGE;
            return guest_copy_out(memory, args[2], &cat, sizeof(cat));
        }
        return guest_copy_out(memory, args[2], &status, sizeof(status));
    }

    KernelDarwinEntitlements *entitlements = malloc(sizeof(*entitlements));
    if (!entitlements) return -LINUX_ENOMEM;
    int names = operation == CS_OPS_IDENTITY || operation == CS_OPS_TEAMID;
    result = kernel_ptable_darwin_signature(table, observer, pid, version, NULL, entitlements,
                                            names || operation == CS_OPS_CDHASH ? KERNEL_DARWIN_SIGNING_METADATA
                                                                                : KERNEL_DARWIN_SIGNING_BLOBS);
    if (operation == CS_OPS_CDHASH) {
        if (!result) {
            if (!entitlements->has_cdhash) result = -LINUX_ENOEXEC;
            else if (args[3] < sizeof(entitlements->cdhash)) result = -LINUX_ERANGE;
            else result = guest_copy_out(memory, args[2], entitlements->cdhash, sizeof(entitlements->cdhash));
        }
        free(entitlements);
        return result;
    }
    if (operation == CS_OPS_PIDOFFSET) {
        if (!result) {
            uint64_t offset = 0;
            if (args[3] < sizeof(offset)) result = -LINUX_ERANGE;
            else result = guest_copy_out(memory, args[2], &offset, sizeof(offset));
        }
        free(entitlements);
        return result;
    }
    if (names) {
        if (!result) {
            const char *str = operation == CS_OPS_IDENTITY ? entitlements->identity : entitlements->team_id;
            if (!str[0]) result = operation == CS_OPS_TEAMID ? -LINUX_ENOENT : -LINUX_ENOEXEC;
            else {
                size_t id_len = strlen(str) + 1;
                uint32_t total = (uint32_t)(8 + id_len);
                uint32_t header[2] = {0, __builtin_bswap32(total)};
                if (args[3] < sizeof(header)) result = -LINUX_ERANGE;
                else if (args[3] < total) {
                    result = guest_copy_out(memory, args[2], header, sizeof(header));
                    if (!result) result = -LINUX_ERANGE;
                } else {
                    uint8_t buf[8 + sizeof(entitlements->identity)];
                    memcpy(buf, header, sizeof(header));
                    memcpy(buf + 8, str, id_len);
                    result = guest_copy_out(memory, args[2], buf, total);
                }
            }
        }
        free(entitlements);
        return result;
    }
    if (!result) {
        const uint8_t *blob = operation == CS_OPS_ENTITLEMENTS_BLOB ? entitlements->xml_bytes : entitlements->bytes;
        uint32_t blob_size = operation == CS_OPS_ENTITLEMENTS_BLOB ? entitlements->xml_size : entitlements->size;
        uint32_t header[2] = {0, __builtin_bswap32(blob_size)};
        if (args[3] < sizeof(header)) result = -LINUX_ERANGE;
        else if (blob_size && args[3] >= blob_size) result = guest_copy_out(memory, args[2], blob, blob_size);
        else {
            result = guest_copy_out(memory, args[2], header, sizeof(header));
            if (!result && blob_size) result = -LINUX_ERANGE;
        }
    }
    free(entitlements);
    return result;
}

static DarwinPort *darwin_port_at(DarwinAbiState *state, size_t index) {
    return &state->port_pages[index / DARWIN_PORT_PAGE][index % DARWIN_PORT_PAGE];
}

// Port names advance by four, independently of slot reuse. A hint avoids
// scanning all pages for a hot name. A stale hint or hash collision has
// no authority: the live port must still have the complete requested name.
static size_t darwin_port_bucket(const DarwinAbiState *state, uint32_t name) {
    _Static_assert(DARWIN_PORTS <= UINT16_MAX, "port hint must fit");
    return ((name >> 2) ^ (name >> 10)) % (sizeof(state->port_hints) / sizeof(state->port_hints[0]));
}

static DarwinPort *darwin_port(DarwinAbiState *state, uint32_t name) {
    if (!name) return NULL;
    size_t bucket = darwin_port_bucket(state, name);
    size_t slot = state->port_hints[bucket];
    if (slot < state->port_slots) {
        DarwinPort *port = darwin_port_at(state, slot);
        if (port->name == name) return port;
    }
    for (size_t i = 0; i < state->port_slots; ++i) {
        DarwinPort *port = darwin_port_at(state, i);
        if (port->name == name) {
            state->port_hints[bucket] = (uint16_t)i;
            return port;
        }
    }
    return NULL;
}

static uint32_t darwin_receive_port(DarwinAbiState *state, uint32_t options, uint32_t limit, uint64_t guard) {
    if (state->next_port >= (UINT32_MAX - 0x110u) / 4) return DARWIN_MACH_PORT_NULL;
    uint32_t index = state->free_port_hint;
    if (index >= state->port_slots || darwin_port_at(state, index)->name) {
        index = 0;
        while (index < state->port_slots && darwin_port_at(state, index)->name) ++index;
    }
    if (index == state->port_slots) {
        if (index == DARWIN_PORTS) return DARWIN_MACH_PORT_NULL;
        if (index % DARWIN_PORT_PAGE == 0) {
            DarwinPort *page = calloc(DARWIN_PORT_PAGE, sizeof(*page));
            if (!page) return DARWIN_MACH_PORT_NULL;
            state->port_pages[index / DARWIN_PORT_PAGE] = page;
        }
        ++state->port_slots;
    }
    // libpthread and os_unfair_lock reserve the low two bits of a thread port name.
    uint32_t name = 0x10f + 4 * ++state->next_port;
    state->port_hints[darwin_port_bucket(state, name)] = (uint16_t)index;
    *darwin_port_at(state, index) = (DarwinPort){.guard = guard, .name = name, .slot = index, .options = options,
                                               .queue_limit = limit, .send_refs = (options & 0x10u) != 0};
    return name;
}

static int darwin_receive_port_create(const GuestMemory *memory, DarwinAbiState *state, uint64_t address,
                                       uint32_t options, uint32_t limit, uint64_t guard, int kind) {
    if (guest_memory_prefix(memory, (GuestAddress){address}, sizeof(uint32_t), GUEST_WRITE) != sizeof(uint32_t))
        return DARWIN_KERN_INVALID_ADDRESS;
    uint32_t name = darwin_receive_port(state, options, limit, guard);
    if (!name) return DARWIN_KERN_NO_SPACE;
    DarwinPort *port = darwin_port(state, name);
    if (guest_copy_out(memory, address, &name, sizeof(name))) {
        *port = (DarwinPort){0};
        return DARWIN_KERN_INVALID_ADDRESS;
    }
    port->kind = kind;
    return DARWIN_KERN_SUCCESS;
}

enum {
    DARWIN_MPO_CONTEXT_AS_GUARD = 1,
    DARWIN_MPO_STRICT = 0x20,
    DARWIN_MPO_IMMOVABLE_RECEIVE = 0x80,
    DARWIN_MPO_SERVICE_PORT = 0x400,
    DARWIN_MPO_CONNECTION_PORT = 0x800,
    DARWIN_MPO_ENFORCE_REPLY_PORT = 0x2000,
    DARWIN_MPO_CONNECTION_PORT_WITH_PORT_ARRAY = 0x10000,
    DARWIN_MPO_PORT_TYPE = 0x1dc00,
    DARWIN_MACH_PORT_QLIMIT_MAX = 1024,
};

static int darwin_manages_service_ports(KernelTask *task) {
    return kernel_getpid(task) == 1 && kernel_cred_capable(kernel_task_cred(task), KERNEL_CAP_SYS_ADMIN);
}

static int darwin_port_construct(KernelTask *task, const uint64_t args[6]) {
    const GuestMemory *memory = task->process->memory;
    DarwinAbiState *state = &task->process->darwin;
    enum { CONTEXT_AS_GUARD = 1, QLIMIT = 2, TEMP_OWNER = 4, IMPORTANCE_RECEIVER = 8, INSERT_SEND_RIGHT = 0x10,
           STRICT = 0x20, DENAP_RECEIVER = 0x40, WORK_INTERVAL_PORT = 0x200, CONNECTION_PORT = 0x800, REPLY_PORT = 0x1000,
           PROVISIONAL_REPLY_PORT = 0x4000, CONNECTION_PORT_WITH_PORT_ARRAY = 0x10000 };
    if (args[0] != DARWIN_TASK_SELF) return DARWIN_MACH_SEND_INVALID_DEST;
    uint32_t options[2];
    if (guest_copy_in(memory, args[1], options, sizeof(options))) return DARWIN_KERN_INVALID_ADDRESS;
    const uint32_t supported = CONTEXT_AS_GUARD | QLIMIT | TEMP_OWNER | IMPORTANCE_RECEIVER | INSERT_SEND_RIGHT |
                               STRICT | DENAP_RECEIVER | DARWIN_MPO_IMMOVABLE_RECEIVE | WORK_INTERVAL_PORT |
                               DARWIN_MPO_SERVICE_PORT | CONNECTION_PORT | REPLY_PORT | DARWIN_MPO_ENFORCE_REPLY_PORT |
                               PROVISIONAL_REPLY_PORT | CONNECTION_PORT_WITH_PORT_ARRAY;
    const uint32_t kind = options[0] & DARWIN_MPO_PORT_TYPE;
    if ((options[0] & ~supported) ||
        (kind && kind != REPLY_PORT && kind != CONNECTION_PORT && kind != DARWIN_MPO_SERVICE_PORT &&
         kind != PROVISIONAL_REPLY_PORT && kind != CONNECTION_PORT_WITH_PORT_ARRAY) ||
        ((options[0] & QLIMIT) && options[1] > DARWIN_MACH_PORT_QLIMIT_MAX))
        return DARWIN_KERN_NOT_SUPPORTED;
    if (kind == DARWIN_MPO_SERVICE_PORT) {
        if (!darwin_manages_service_ports(task)) return DARWIN_KERN_DENIED;
        if ((options[0] & CONTEXT_AS_GUARD) && !(options[0] & STRICT)) return DARWIN_KERN_INVALID_ARGUMENT;
        uint64_t info_address;
        struct { char name[255]; uint8_t domain; } info;
        if (guest_copy_in(memory, args[1] + sizeof(options), &info_address, sizeof(info_address)) ||
            guest_copy_in(memory, info_address, &info, sizeof(info)))
            return DARWIN_KERN_INVALID_ADDRESS;
        if (!memchr(info.name, 0, sizeof(info.name))) return DARWIN_KERN_INVALID_ARGUMENT;
    }
    return darwin_receive_port_create(memory, state, args[3], options[0], options[0] & QLIMIT ? options[1] : 5,
                                       args[2], DARWIN_PORT_RECEIVE);
}

DarwinPort *kernel_darwin_receive_port(DarwinAbiState *state, uint32_t name) {
    DarwinPort *port = darwin_port(state, name);
    return port && port->kind == DARWIN_PORT_RECEIVE ? port : NULL;
}

enum {
    MACH_SEND = 1, MACH_RECEIVE = 2, MACH_RECEIVE_LARGE = 4, MACH_SEND_TIMEOUT = 0x10, MACH_RECEIVE_TIMEOUT = 0x100,
    MACH_RECEIVE_INTERRUPT = 0x400,
    MACH_SEND_INVALID_DATA = 0x10000002, MACH_SEND_TIMED_OUT = 0x10000004,
    MACH_SEND_INTERRUPTED = 0x10000007,
    MACH_SEND_INVALID_RIGHT = 0x1000000a, MACH_RECEIVE_INVALID_NAME = 0x10004002,
    MACH_RECEIVE_TIMED_OUT = 0x10004003, MACH_RECEIVE_TOO_LARGE = 0x10004004,
    MACH_RECEIVE_INTERRUPTED = 0x10004005, MACH_RECEIVE_PORT_CHANGED = 0x10004006, MACH_RECEIVE_INVALID_DATA = 0x10004008,
    MACH_RECEIVE_PORT_DIED = 0x10004009, MACH_RECEIVE_IN_SET = 0x1000400a,
    MACH_MOVE_RECEIVE = 16, MACH_MOVE_SEND = 17, MACH_MOVE_SEND_ONCE = 18,
    MACH_COPY_SEND = 19, MACH_MAKE_SEND = 20, MACH_MAKE_SEND_ONCE = 21,
    MACH_MESSAGE_MAX = 64 * 1024, MACH_CHANNEL_DESCRIPTORS = KERNEL_CHANNEL_OBJECTS,
    MACH_CHANNEL_TASK_SELF = 250, // distinguish direct self transfers from name-only rights
    MACH_CHANNEL_TASK_ID_TOKEN = 251, // private descriptor type for a task identity token
    MACH_CHANNEL_IOKIT = 252, // private descriptor type for a sent IOKit service/accelerator port (payload = iokit_object)
    MACH_CHANNEL_AUDIT_SESSION = 253, // private descriptor type for a sent audit_session_t (payload = asid)
    MACH_CHANNEL_TASK_NAME = 254, // private descriptor type for a sent task_name_t (payload = pid)
    MACH_CHANNEL_OBJECT = 255, // private descriptor type for a queued shared memory receipt
};

// Channel messages have no host pointers or guest-local port names. The receiving
// space assigns those names and supplies its own receive name and sequence number.
typedef struct {
    DarwinMachHeader header;
    uint32_t audit[8], reply_channel;
    uint32_t backup_name;
    uint64_t backup_guard;
} DarwinMachEnvelope;

typedef struct DarwinMachPacket {
    struct DarwinMachPacket *next;
    uint64_t record_sequence;
    unsigned char *forwarded;
    int from_channel;
    DarwinMachHeader header;
    uint32_t audit[8];
    uint32_t backup_name;
    uint64_t backup_guard;
    KernelChannelObjects objects;
    unsigned char body[];
} DarwinMachPacket;

typedef struct DarwinMachWait {
    struct DarwinMachWait *next;
    KernelThreadBlocker blocker;
    int result;
} DarwinMachWait;

static void darwin_mach_forget_unreferenced(DarwinAbiState *state, DarwinPort *port);
static int darwin_mach_descriptor_count(const void *body, size_t size, uint32_t *count);

static int darwin_service_reply(KernelTask *task, const DarwinHost *darwin,
                                uint32_t service_flags, unsigned char *native, uint32_t local,
                                uint64_t address, uint32_t capacity);

static void darwin_mach_release_objects(DarwinAbiState *state, const KernelChannelObjects *objects) {
    if (!objects->count) return;
    for (uint32_t i = 0; i < objects->count; ++i)
        kernel_object_receipt_drop(state->channels->objects, objects->ids[i]);
    kernel_instance_reap_darwin_backings(state->memory_instance);
}

static void darwin_mach_pop(DarwinAbiState *state, const DarwinHost *darwin, DarwinPort *port) {
    DarwinMachPacket *packet = port->messages;
    port->messages = packet->next;
    if (!port->messages) port->last_message = NULL;
    --port->message_count;
    if (port->senders) kernel_blocker_signal(&port->senders->blocker, 0);
    // Removing a packet only creates queue capacity. It does not change
    // membership in the active port list. Recheck for messages already
    // present at the last poll, including pending no-senders delivery.
    if (port->channel_owner && (port->no_senders_notify ||
        (port->channel && state->channels && kernel_channel_may_receive(state->channels, port->channel))))
        state->mach_refill = 1;
    darwin_mach_release_objects(state, &packet->objects);
    if (packet->forwarded) {
        if (darwin->service_discard) darwin->service_discard(packet->forwarded);
        free(packet->forwarded);
    }
    free(packet);
}

static void darwin_mach_send_once_notify_channel(KernelChannels *channels, uint32_t channel) {
    if (!channels || !channel) return;
    DarwinMachEnvelope notify = {
        .header = {.bits = 18u << 8, .size = sizeof(DarwinMachHeader), .id = 71 /* MACH_NOTIFY_SEND_ONCE */},
    };
    KernelChannelPart part = {&notify, sizeof(notify)};
    (void)kernel_channel_try_send_urgent(channels, channel, &part, 1, 0);
}

static void darwin_mach_send_once_notify(DarwinAbiState *state, DarwinPort *port) {
    if (!port || !state->channels || port->kind != DARWIN_PORT_REMOTE || !port->channel) return;
    darwin_mach_send_once_notify_channel(state->channels, port->channel);
}

static void darwin_mach_drop_reply(DarwinAbiState *state, const DarwinMachHeader *header, int notify) {
    DarwinPort *reply = darwin_port(state, header->remote_port);
    if (!reply) return;
    if ((header->bits & 255) == MACH_MOVE_SEND_ONCE && reply->send_once_refs) {
        if (notify) darwin_mach_send_once_notify(state, reply);
        --reply->send_once_refs;
        darwin_mach_forget_unreferenced(state, reply);
    } else if ((header->bits & 255) == MACH_MOVE_SEND && reply->send_refs) {
        --reply->send_refs;
        darwin_mach_forget_unreferenced(state, reply);
    }
}

static void darwin_mach_stage_moves(DarwinAbiState *state, uint32_t carrier, const void *body, size_t length) {
    uint32_t count;
    if (!darwin_mach_descriptor_count(body, length, &count)) return;
    uint32_t handles[MACH_CHANNEL_DESCRIPTORS];
    size_t receives = 0;
    size_t offset = sizeof(count);
    for (uint32_t i = 0; i < count && offset + sizeof(DarwinMachPortDescriptor) <= length; ++i) {
        const unsigned char *at = (const unsigned char *)body + offset;
        uint8_t type = at[11];
        if (type == 1 || type == 2 || type == 3) {
            if (offset + sizeof(DarwinMachOolDescriptor) > length) break;
            offset += sizeof(DarwinMachOolDescriptor);
            continue;
        }
        if (type == 4) {
            if (offset + sizeof(DarwinMachGuardedPortDescriptor) > length) break;
            DarwinMachGuardedPortDescriptor guarded;
            memcpy(&guarded, at, sizeof(guarded));
            if (guarded.disposition == MACH_MOVE_RECEIVE && guarded.name && guarded.name != UINT32_MAX &&
                receives < MACH_CHANNEL_DESCRIPTORS)
                handles[receives++] = guarded.name;
            offset += sizeof(guarded);
            continue;
        }
        DarwinMachPortDescriptor descriptor;
        memcpy(&descriptor, at, sizeof(descriptor));
        if (!descriptor.type && descriptor.disposition == MACH_MOVE_RECEIVE && descriptor.name &&
            descriptor.name != UINT32_MAX && receives < MACH_CHANNEL_DESCRIPTORS)
            handles[receives++] = descriptor.name;
        offset += sizeof(descriptor);
    }
    if (receives) kernel_channel_stage_moves(state->channels, carrier, handles, receives);
}

static void darwin_mach_discard_moves(DarwinAbiState *state, uint32_t carrier, const void *body, size_t length) {
    uint32_t count;
    if (!darwin_mach_descriptor_count(body, length, &count)) return;
    size_t offset = sizeof(count);
    for (uint32_t i = 0; i < count && offset + sizeof(DarwinMachPortDescriptor) <= length; ++i) {
        const unsigned char *at = (const unsigned char *)body + offset;
        uint8_t type = at[11];
        if (type == 1 || type == 2 || type == 3) {
            if (offset + sizeof(DarwinMachOolDescriptor) > length) break;
            offset += sizeof(DarwinMachOolDescriptor);
            continue;
        }
        if (type == 4) {
            if (offset + sizeof(DarwinMachGuardedPortDescriptor) > length) break;
            DarwinMachGuardedPortDescriptor guarded;
            memcpy(&guarded, at, sizeof(guarded));
            if (guarded.disposition == MACH_MOVE_RECEIVE)
                kernel_channel_discard_move(state->channels, carrier, guarded.name);
            else if (guarded.disposition == MACH_MOVE_SEND_ONCE && guarded.name && guarded.name != UINT32_MAX)
                darwin_mach_send_once_notify_channel(state->channels, guarded.name);
            offset += sizeof(guarded);
            continue;
        }
        DarwinMachPortDescriptor descriptor;
        memcpy(&descriptor, at, sizeof(descriptor));
        if (!descriptor.type && descriptor.disposition == MACH_MOVE_RECEIVE)
            kernel_channel_discard_move(state->channels, carrier, descriptor.name);
        else if (!descriptor.type && descriptor.disposition == MACH_MOVE_SEND_ONCE && descriptor.name &&
                 descriptor.name != UINT32_MAX)
            darwin_mach_send_once_notify_channel(state->channels, descriptor.name);
        offset += sizeof(descriptor);
    }
}

static void darwin_mach_discard_packet(DarwinAbiState *state, const DarwinHost *darwin, DarwinPort *port) {
    DarwinMachPacket *packet = port->messages;
    if (packet->from_channel && (packet->header.bits & 0x80000000u))
        darwin_mach_discard_moves(state, port->channel, packet->body, packet->header.size - sizeof(packet->header));
    darwin_mach_drop_reply(state, &packet->header, 1);
    darwin_mach_pop(state, darwin, port);
}

static void darwin_mach_drain_channel_send_once(DarwinAbiState *state, uint32_t channel) {
    if (!state->channels || !channel || !kernel_channel_ready(state->channels, channel)) return;
    unsigned char *buffer = malloc(KERNEL_CHANNEL_PAYLOAD);
    if (!buffer) return;
    for (unsigned drained = 0; drained < KERNEL_CHANNEL_SLOTS; ++drained) {
        KernelChannelObjects objects = {0};
        int64_t length = kernel_channel_receive_objects(state->channels, channel, buffer, KERNEL_CHANNEL_PAYLOAD,
                                                        NULL, &objects);
        for (uint32_t i = 0; i < objects.count; ++i)
            kernel_object_receipt_drop(state->channels->objects, objects.ids[i]);
        if (length < (int64_t)sizeof(DarwinMachEnvelope)) break;
        DarwinMachEnvelope envelope;
        memcpy(&envelope, buffer, sizeof(envelope));
        if ((envelope.header.bits & 0x80000000u) && (size_t)length > sizeof(envelope))
            darwin_mach_discard_moves(state, channel, buffer + sizeof(envelope), (size_t)length - sizeof(envelope));
        if ((envelope.header.bits & 255u) == MACH_MOVE_SEND_ONCE && envelope.reply_channel)
            darwin_mach_send_once_notify_channel(state->channels, envelope.reply_channel);
    }
    free(buffer);
}

static void darwin_kevent_wake_all(DarwinAbiState *state, int kq);

static void darwin_mach_clear(DarwinAbiState *state, const DarwinHost *darwin, DarwinPort *port) {
    if (port->receiver && darwin->service_receiver_close) darwin->service_receiver_close(port->receiver);
    while (port->messages) darwin_mach_discard_packet(state, darwin, port);
    if (port->channel_owner && state->channels && port->channel_owner == state->channels->table->self) {
        darwin_mach_drain_channel_send_once(state, port->channel);
        kernel_channel_release(state->channels, port->channel, port->channel_owner);
    }
    kernel_instance_reap_darwin_backings(state->memory_instance);
    if (port->members) {
        for (size_t word = 0; word < DARWIN_PORT_WORDS; ++word)
            for (uint64_t members = port->members[word]; members; members &= members - 1)
                --darwin_port_at(state, 64 * word + __builtin_ctzll(members))->sets;
        free(port->members);
        port->members = NULL;
    } else if (port->sets) {
        size_t slot = port->slot;
        uint64_t member = UINT64_C(1) << (slot % 64);
        for (size_t i = 0; i < state->port_slots; ++i) {
            DarwinPort *set = darwin_port_at(state, i);
            if (set->members) set->members[slot / 64] &= ~member;
        }
    }
    for (DarwinMachWait *wait = port->receivers; wait; wait = wait->next) {
        wait->result = MACH_RECEIVE_PORT_DIED;
        kernel_blocker_signal(&wait->blocker, 0);
    }
    for (DarwinMachWait *wait = port->senders; wait; wait = wait->next) {
        wait->result = DARWIN_MACH_SEND_INVALID_DEST;
        kernel_blocker_signal(&wait->blocker, 0);
    }
    kernel_darwin_workqueue_mach_removed(state, port->name);
    const size_t kevent_cap = sizeof(state->kevents) / sizeof(state->kevents[0]);
    int had_kevent = 0;
    for (size_t s = 0; s < kevent_cap; ++s) {
        if (state->kevents[s].active && state->kevents[s].filter == -8 /* EVFILT_MACHPORT */ &&
            state->kevents[s].ident == port->name) {
            state->kevents[s].active = 0;
            had_kevent = 1;
        }
    }
    if (had_kevent) darwin_kevent_wake_all(state, -1);
}

static int darwin_port_set_member(DarwinAbiState *state, const uint64_t args[8], int insert) {
    if (args[0] != DARWIN_TASK_SELF) return DARWIN_MACH_SEND_INVALID_DEST;
    DarwinPort *port = darwin_port(state, (uint32_t)args[1]);
    DarwinPort *set = darwin_port(state, (uint32_t)args[2]);
    if (!port || !set) return DARWIN_KERN_INVALID_NAME;
    if (port->kind != DARWIN_PORT_RECEIVE || set->kind != DARWIN_PORT_SET) return DARWIN_KERN_INVALID_RIGHT;
    if (!set->members) {
        if (!insert) return DARWIN_KERN_NOT_IN_SET;
        set->members = calloc(DARWIN_PORT_WORDS, sizeof(*set->members));
        if (!set->members) return DARWIN_KERN_NO_SPACE;
    }
    size_t slot = port->slot;
    uint64_t member = UINT64_C(1) << (slot % 64);
    uint64_t *members = &set->members[slot / 64];
    if (!insert) {
        if (!(*members & member)) return DARWIN_KERN_NOT_IN_SET;
        *members &= ~member;
        --port->sets;
        return DARWIN_KERN_SUCCESS;
    }
    if (*members & member) return DARWIN_KERN_ALREADY_IN_SET;
    *members |= member;
    ++port->sets;
    if (set->receivers) kernel_blocker_signal(&set->receivers->blocker, 0);
    for (DarwinMachWait *wait = port->receivers; wait; wait = wait->next) {
        wait->result = MACH_RECEIVE_PORT_CHANGED;
        kernel_blocker_signal(&wait->blocker, 0);
    }
    return DARWIN_KERN_SUCCESS;
}

static void darwin_mach_remove_receive(DarwinAbiState *state, const DarwinHost *darwin, DarwinPort *port,
                                       uint32_t remaining_sends) {
    uint32_t name = port->name, slot = port->slot;
    uint32_t channel = port->channel;
    darwin_mach_clear(state, darwin, port);
    *port = (DarwinPort){0};
    if (remaining_sends && channel && !kernel_channel_aborted(state->channels, channel)) {
        *port = (DarwinPort){.name = name, .slot = slot, .kind = DARWIN_PORT_REMOTE, .channel = channel,
                            .send_refs = remaining_sends};
        if (state->channels) {
            port->counted_sender = 1;
            kernel_channel_sender_add(state->channels, channel);
        }
    } else if (remaining_sends) {
        *port = (DarwinPort){.name = name, .slot = slot, .kind = DARWIN_PORT_DEAD, .dead_refs = remaining_sends};
    }
}

static int darwin_port_destruct(DarwinAbiState *state, const DarwinHost *darwin, const uint64_t args[8]) {
    if (args[0] != DARWIN_TASK_SELF) return DARWIN_MACH_SEND_INVALID_DEST;
    DarwinPort *port = kernel_darwin_receive_port(state, (uint32_t)args[1]);
    if (!port) return DARWIN_KERN_INVALID_NAME;
    if ((port->options & 1) && port->guard != args[3]) return DARWIN_KERN_INVALID_ARGUMENT;
    int32_t delta = (int32_t)args[2];
    int64_t remaining = (int64_t)port->send_refs + delta;
    if (delta > 0 || remaining < 0) return DARWIN_KERN_INVALID_ARGUMENT;
    darwin_mach_remove_receive(state, darwin, port, (uint32_t)remaining);
    return DARWIN_KERN_SUCCESS;
}

static int darwin_port_guard(DarwinAbiState *state, const uint64_t args[8], int guard) {
    enum { GUARDED = 1, STRICT = 0x20 };
    if (args[0] != DARWIN_TASK_SELF) return DARWIN_MACH_SEND_INVALID_DEST;
    DarwinPort *port = darwin_port(state, (uint32_t)args[1]);
    if (!port) return DARWIN_KERN_INVALID_NAME;
    if (port->kind != DARWIN_PORT_RECEIVE) return DARWIN_KERN_INVALID_RIGHT;
    if (guard) {
        if (port->options & GUARDED) return DARWIN_KERN_INVALID_ARGUMENT;
        port->options |= GUARDED | (args[3] ? STRICT : 0);
        port->guard = args[2];
    } else {
        if (!(port->options & GUARDED) || port->guard != args[2]) return DARWIN_KERN_INVALID_ARGUMENT;
        port->options &= ~(unsigned)(GUARDED | STRICT);
        port->guard = 0;
    }
    return DARWIN_KERN_SUCCESS;
}

static int darwin_port_get_refs(KernelTask *task, uint64_t address, uint32_t local,
                                uint32_t sent, uint32_t capacity) {
#pragma pack(push, 4)
    struct { DarwinMachHeader header; uint8_t ndr[8]; uint32_t name, right; } request;
    struct { DarwinMachHeader header; uint8_t ndr[8]; int32_t result; uint32_t refs;
             uint32_t trailer_type, trailer_size; } reply = {0};
#pragma pack(pop)
    const GuestMemory *memory = task->process->memory;
    if (sent != sizeof(request) || capacity < sizeof(reply)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return DARWIN_KERN_INVALID_ADDRESS;
    DarwinAbiState *state = &task->process->darwin;
    DarwinPort *port = darwin_port(state, request.name);
    reply.header = (DarwinMachHeader){.bits = 18u << 8, .size = sizeof(reply) - 8, .local_port = local, .id = 3307};
    reply.ndr[4] = 1;
    reply.trailer_size = 8;
    if (!port) {
        DarwinMachStatusReply error = {.header = reply.header, .ndr = {[4] = 1}, .trailer_size = 8};
        error.header.size = offsetof(DarwinMachStatusReply, trailer_type);
        error.result = DARWIN_KERN_INVALID_NAME;
        return guest_copy_out(memory, address, &error, sizeof(error)) ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
    }
    switch (request.right) {
    case 0: reply.refs = port->send_refs; break; // MACH_PORT_RIGHT_SEND
    case 1: reply.refs = port->kind == DARWIN_PORT_RECEIVE ? 1 : 0; break; // MACH_PORT_RIGHT_RECEIVE
    case 2: reply.refs = port->send_once_refs; break; // MACH_PORT_RIGHT_SEND_ONCE
    case 3: reply.refs = port->kind == DARWIN_PORT_SET ? 1 : 0; break; // MACH_PORT_RIGHT_PORT_SET
    case 4: reply.refs = port->kind == DARWIN_PORT_DEAD ? port->dead_refs : 0; break; // MACH_PORT_RIGHT_DEAD_NAME
    default: {
        DarwinMachStatusReply error = {.header = reply.header, .ndr = {[4] = 1}, .trailer_size = 8};
        error.header.size = offsetof(DarwinMachStatusReply, trailer_type);
        error.result = DARWIN_KERN_INVALID_ARGUMENT;
        return guest_copy_out(memory, address, &error, sizeof(error)) ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
    }
    }
    return guest_copy_out(memory, address, &reply, sizeof(reply)) ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
}

static int darwin_port_peek(KernelTask *task, uint64_t address, uint32_t local,
                            uint32_t sent, uint32_t capacity) {
#pragma pack(push, 4)
    struct {
        DarwinMachHeader header;
        uint8_t ndr[8];
        uint32_t name, trailer_type, seqno, trailer_count;
    } request;
    struct {
        DarwinMachHeader header;
        uint8_t ndr[8];
        int32_t result;
        uint32_t seqno, msg_size;
        int32_t msg_id;
        uint32_t trailer_count;
        uint8_t trailer_info[68];
        uint32_t trailer_type, trailer_size;
    } reply = {0};
#pragma pack(pop)
    const GuestMemory *memory = task->process->memory;
    if (sent != sizeof(request) || capacity < sizeof(DarwinMachStatusReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return DARWIN_KERN_INVALID_ADDRESS;
    DarwinAbiState *state = &task->process->darwin;
    DarwinPort *port = darwin_port(state, request.name);
    DarwinMachStatusReply status = {
        .header = {.bits = 18u << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                   .local_port = local, .id = 3309},
        .ndr = {[4] = 1},
        .trailer_size = 8,
    };
    if (!port) {
        status.result = DARWIN_KERN_INVALID_NAME;
        return guest_copy_out(memory, address, &status, sizeof(status)) ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
    }
    if (port->kind != DARWIN_PORT_RECEIVE) {
        status.result = DARWIN_KERN_INVALID_RIGHT;
        return guest_copy_out(memory, address, &status, sizeof(status)) ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
    }
    const int has_msg = port->messages != NULL ||
                        (port->channel && state->channels && kernel_channel_ready(state->channels, port->channel));
    if (!has_msg) {
        status.result = DARWIN_KERN_FAILURE;
        return guest_copy_out(memory, address, &status, sizeof(status)) ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
    }
    uint32_t tcnt = request.trailer_count > 68u ? 68u : request.trailer_count;
    uint32_t padded = (tcnt + 3u) & ~3u;
    size_t body_size = offsetof(__typeof__(reply), trailer_info) + padded;
    if (capacity < body_size + 8u) return DARWIN_KERN_INVALID_ARGUMENT;
    reply.header = (DarwinMachHeader){.bits = 18u << 8, .size = (uint32_t)body_size, .local_port = local, .id = 3309};
    reply.ndr[4] = 1;
    reply.result = DARWIN_KERN_SUCCESS;
    reply.seqno = request.seqno ? request.seqno : 1u;
    reply.msg_size = port->messages ? port->messages->header.size : (uint32_t)sizeof(DarwinMachHeader);
    reply.msg_id = port->messages ? port->messages->header.id : 0;
    reply.trailer_count = tcnt;
    if (tcnt >= 8u) {
        uint32_t tr[2] = {0u, 8u};
        memcpy(reply.trailer_info, tr, sizeof(tr));
    }
    uint32_t msg_trailer[2] = {0u, 8u};
    if (guest_copy_out(memory, address, &reply, body_size) ||
        guest_copy_out(memory, address + body_size, msg_trailer, sizeof(msg_trailer)))
        return DARWIN_KERN_INVALID_ADDRESS;
    return DARWIN_KERN_SUCCESS;
}

static int darwin_port_extract_right(KernelTask *task, uint64_t address, uint32_t local,
                                     uint32_t sent, uint32_t capacity) {
#pragma pack(push, 4)
    struct { DarwinMachHeader header; uint8_t ndr[8]; uint32_t name, msgt_name; } request;
    struct {
        DarwinMachHeader header;
        uint32_t descriptor_count;
        uint32_t port_name;
        uint32_t pad1;
        uint16_t pad2;
        uint8_t disposition;
        uint8_t type;
        uint32_t trailer_type, trailer_size;
    } reply = {0};
#pragma pack(pop)
    const GuestMemory *memory = task->process->memory;
    if (sent != sizeof(request) || capacity < sizeof(reply)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return DARWIN_KERN_INVALID_ADDRESS;
    DarwinAbiState *state = &task->process->darwin;
    DarwinPort *port = darwin_port(state, request.name);
    int32_t err = 0;
    uint8_t out_disp = 0;
    if (!port) {
        err = DARWIN_KERN_INVALID_NAME;
    } else {
        switch (request.msgt_name) {
        case MACH_MAKE_SEND_ONCE:
            if (port->kind != DARWIN_PORT_RECEIVE || port->send_once_refs == UINT16_MAX)
                err = DARWIN_KERN_INVALID_RIGHT;
            else { ++port->send_once_refs; out_disp = MACH_MOVE_SEND_ONCE; }
            break;
        case MACH_MAKE_SEND:
            if (port->kind != DARWIN_PORT_RECEIVE || port->send_refs == UINT16_MAX)
                err = DARWIN_KERN_INVALID_RIGHT;
            else { ++port->send_refs; out_disp = MACH_MOVE_SEND; }
            break;
        case MACH_COPY_SEND:
            if (!port->send_refs || port->send_refs == UINT16_MAX)
                err = DARWIN_KERN_INVALID_RIGHT;
            else { ++port->send_refs; out_disp = MACH_MOVE_SEND; }
            break;
        case MACH_MOVE_SEND:
            if (!port->send_refs) err = DARWIN_KERN_INVALID_RIGHT;
            else out_disp = MACH_MOVE_SEND;
            break;
        case MACH_MOVE_SEND_ONCE:
            if (!port->send_once_refs) err = DARWIN_KERN_INVALID_RIGHT;
            else out_disp = MACH_MOVE_SEND_ONCE;
            break;
        case MACH_MOVE_RECEIVE:
            if (port->kind != DARWIN_PORT_RECEIVE) err = DARWIN_KERN_INVALID_RIGHT;
            else out_disp = MACH_MOVE_RECEIVE;
            break;
        default:
            err = DARWIN_KERN_INVALID_ARGUMENT;
            break;
        }
    }
    if (err) {
        DarwinMachStatusReply error = {
            .header = {.bits = 18u << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                       .local_port = local, .id = 3315},
            .ndr = {[4] = 1},
            .result = err,
            .trailer_size = 8,
        };
        return guest_copy_out(memory, address, &error, sizeof(error)) ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
    }
    reply.header = (DarwinMachHeader){
        .bits = UINT32_C(0x80000000) | (18u << 8),
        .size = sizeof(reply) - 8,
        .local_port = local,
        .id = 3315,
    };
    reply.descriptor_count = 1;
    reply.port_name = request.name;
    reply.disposition = out_disp;
    reply.type = 0; // MACH_MSG_PORT_DESCRIPTOR
    reply.trailer_size = 8;
    return guest_copy_out(memory, address, &reply, sizeof(reply)) ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
}

static int darwin_port_context_reply(KernelTask *task, uint64_t address, uint32_t local,
                                      uint32_t sent, uint32_t capacity) {
#pragma pack(push, 4)
    struct { DarwinMachHeader header; uint8_t ndr[8]; int32_t result; uint64_t context;
             uint32_t trailer_type, trailer_size; } reply = {0};
#pragma pack(pop)
    const GuestMemory *memory = task->process->memory;
    DarwinMachIntRequest request;
    if (sent != sizeof(request) || capacity < sizeof(reply)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return DARWIN_KERN_INVALID_ADDRESS;
    DarwinPort *port = darwin_port(&task->process->darwin, (uint32_t)request.value);
    reply.header = (DarwinMachHeader){.bits = 18u << 8, .size = sizeof(reply) - 8, .local_port = local, .id = 3328};
    reply.ndr[4] = 1;
    reply.trailer_size = 8;
    if (!port || port->kind != DARWIN_PORT_RECEIVE) {
        DarwinMachStatusReply error = {.header = reply.header, .ndr = {[4] = 1}, .trailer_size = 8};
        error.header.size = offsetof(DarwinMachStatusReply, trailer_type);
        error.result = port ? DARWIN_KERN_INVALID_RIGHT : DARWIN_KERN_INVALID_NAME;
        return guest_copy_out(memory, address, &error, sizeof(error)) ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
    }
    if (!(port->options & 0x20u)) reply.context = port->guard;
    return guest_copy_out(memory, address, &reply, sizeof(reply)) ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
}

static int darwin_port_set_context(KernelTask *task, uint64_t address, uint32_t local,
                                   uint32_t sent, uint32_t capacity) {
#pragma pack(push, 4)
    struct {
        DarwinMachHeader header;
        uint8_t ndr[8];
        uint32_t name;
        uint64_t context;
    } request;
#pragma pack(pop)
    const GuestMemory *memory = task->process->memory;
    if (sent != sizeof(request) || capacity < sizeof(DarwinMachStatusReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return DARWIN_KERN_INVALID_ADDRESS;
    DarwinPort *port = darwin_port(&task->process->darwin, request.name);
    DarwinMachStatusReply reply = {
        .header = {.bits = 18u << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                   .local_port = local, .id = 3329},
        .ndr = {[4] = 1},
        .trailer_size = 8,
    };
    if (!port || port->kind != DARWIN_PORT_RECEIVE)
        reply.result = port ? DARWIN_KERN_INVALID_RIGHT : DARWIN_KERN_INVALID_NAME;
    else if (port->options & 0x20u)
        reply.result = DARWIN_KERN_INVALID_ARGUMENT;
    else
        port->guard = request.context;
    return guest_copy_out(memory, address, &reply, sizeof(reply)) ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
}

static int darwin_mach_copyout_channel(KernelTask *task, const DarwinHost *darwin, uint32_t carrier, DarwinMachPacket *packet,
                                        uint64_t address, uint32_t padded, const uint32_t *trailer);
static uint32_t darwin_iokit_import_port(DarwinAbiState *state, const DarwinHost *darwin, uint16_t object);

int kernel_darwin_receive_message(KernelTask *task, const DarwinHost *darwin,
                                   DarwinPort *port, uint64_t address,
                                   uint32_t capacity, uint32_t options, uint32_t *size) {
    DarwinMachPacket *packet = port->messages;
    if (!packet) return MACH_RECEIVE_TIMED_OUT;
    const GuestMemory *memory = task->process->memory;
    uint32_t aligned = (packet->header.size + 3) & ~3u;
    uint32_t trailer[17] = {0, 8, port->sequence, 0, 0};
    switch ((options >> 24) & 15) {
    case 1: trailer[1] = 12; break;
    case 2: trailer[1] = 20; break;
    case 3: trailer[1] = 52; break;
    case 4: trailer[1] = 60; break;
    case 5: trailer[1] = 64; break;
    case 6: case 7: trailer[1] = 68; break;
    }
    memcpy(trailer + 5, packet->audit, sizeof(packet->audit));
    memcpy(trailer + 13, &port->guard, sizeof(port->guard));
    if (packet->forwarded) memcpy(&trailer[1], packet->forwarded + aligned + 4, sizeof(trailer[1]));
    *size = aligned + trailer[1];
    if (capacity < *size) {
        if (options & MACH_RECEIVE_LARGE) {
            DarwinMachHeader header = {.size = packet->header.size};
            if (options & 8) header.local_port = port->name;
            if (capacity >= sizeof(header)) {
                unsigned held = task->locks_held;
                kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
                int error = guest_copy_out(memory, address, &header, sizeof(header));
                kernel_lock_narrow(task, held);
                if (error) return MACH_RECEIVE_INVALID_DATA;
            }
        } else {
            darwin_mach_discard_packet(&task->process->darwin, darwin, port);
        }
        return MACH_RECEIVE_TOO_LARGE;
    }
    if (packet->forwarded) {
        // Mapping out-of-line data may drop the ABI lock. Claim the packet
        // before copyout so another receiver cannot destroy its host mappings.
        unsigned char *forwarded = packet->forwarded;
        packet->forwarded = NULL;
        uint32_t name = port->name, flags = port->service_flags;
        darwin_mach_pop(&task->process->darwin, darwin, port);
        int result = darwin_service_reply(task, darwin, flags, forwarded, name, address, capacity);
        if (darwin->service_discard) darwin->service_discard(forwarded);
        free(forwarded);
        if (!result && port->name == name) ++port->sequence;
        return result;
    }
    if (packet->from_channel && (packet->header.bits & 0x80000000u)) {
        if (guest_memory_prefix(memory, (GuestAddress){address}, *size, GUEST_WRITE) != *size)
            return MACH_RECEIVE_INVALID_DATA;
        int error = darwin_mach_copyout_channel(task, darwin, port->channel, packet, address,
                                               aligned - sizeof(packet->header), trailer);
        if (error) return error;
    } else {
        // The ABI lock pins the queued packet, not the region table. Keep
        // validation and all three inline copies in one MM read transaction.
        // Never hold this extra lock while waiting, mapping OOL data or polling.
        unsigned held = task->locks_held;
        kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
        int error = guest_memory_prefix(memory, (GuestAddress){address}, *size, GUEST_WRITE) != *size ||
                    guest_copy_out(memory, address, &packet->header, sizeof(packet->header)) ||
                    guest_copy_out(memory, address + sizeof(packet->header), packet->body, aligned - sizeof(packet->header)) ||
                    guest_copy_out(memory, address + aligned, trailer, trailer[1]);
        kernel_lock_narrow(task, held);
        if (error) return MACH_RECEIVE_INVALID_DATA;
    }
    if (task->record.log)
        record_ipc(task, REC_MACH_RECEIVE, port->channel, packet->record_sequence,
                   port->name, 0, 0, (uint32_t)packet->header.id, 0, 0);
    ++port->sequence;
    darwin_mach_pop(&task->process->darwin, darwin, port);
    if (port->channel_owner) kernel_darwin_poll_mach(task, darwin);
    return DARWIN_KERN_SUCCESS;
}

static void darwin_mach_signal_receivers(DarwinAbiState *state, DarwinPort *port) {
    if (port->receivers) kernel_blocker_signal(&port->receivers->blocker, 0);
    if (port->sets) {
        size_t slot = port->slot;
        uint64_t member = UINT64_C(1) << (slot % 64);
        for (size_t i = 0; i < state->port_slots; ++i) {
            DarwinPort *set = darwin_port_at(state, i);
            if (set->members && (set->members[slot / 64] & member) && set->receivers)
                kernel_blocker_signal(&set->receivers->blocker, 0);
        }
    }
}

typedef struct DarwinKeventWait {
    struct DarwinKeventWait *next;
    int kq;
    KernelThreadBlocker *blocker;
    const GuestPollFd *fds;
    size_t count;
} DarwinKeventWait;

static void kevent_unlink_wait(DarwinAbiState *state, DarwinKeventWait *wait) {
    DarwinKeventWait **entry = &state->kevent_waiters;
    while (*entry && *entry != wait) entry = &(*entry)->next;
    if (*entry) *entry = wait->next;
}

static void darwin_kevent_wake_all(DarwinAbiState *state, int kq) {
    for (DarwinKeventWait *w = state->kevent_waiters; w; w = w->next) {
        if (!w->fds) {
            if (kq < 0 || w->kq == kq) kernel_blocker_signal(w->blocker, 0);
        } else if (kq >= 0) {
            for (size_t i = 0; i < w->count; ++i) {
                if (w->fds[i].fd == kq && (w->fds[i].events & (GUEST_EVENT_IN | GUEST_EVENT_RDNORM))) {
                    kernel_blocker_signal(w->blocker, 0);
                    break;
                }
            }
        }
    }
}

static void darwin_mach_enqueue(KernelTask *task, const DarwinHost *darwin,
                                DarwinPort *port, DarwinMachPacket *packet) {
    // Polling a channel moves a message into the port. The receiver can be
    // a different thread and is known only after a successful copyout.
    if (task && task->record.log) {
        if (!packet->from_channel)
            packet->record_sequence = (UINT64_C(1) << 62) |
                __atomic_add_fetch(&task->record.log->local_mach, 1, __ATOMIC_RELAXED);
        record_ipc(task, packet->from_channel ? REC_MACH_ROUTE : REC_MACH_SEND,
                   port->channel, packet->record_sequence, port->name, task->process->pid,
                   0, (uint32_t)packet->header.id, 0, 0);
    }
    if (port->last_message) port->last_message->next = packet;
    else port->messages = packet;
    port->last_message = packet;
    ++port->message_count;
    darwin_mach_signal_receivers(&task->process->darwin, port);
    darwin_kevent_wake_all(&task->process->darwin, -1);
    kernel_darwin_workqueue_mach_ready(task, darwin, port->name);
}

static int darwin_mach_export(KernelTask *task, DarwinPort *port) {
    if (port->channel) return DARWIN_KERN_SUCCESS;
    Instance *instance = task->process->instance;
    if (!instance || !instance->channels || !instance->wake || !instance->events)
        return DARWIN_KERN_NOT_SUPPORTED;
    KernelChannels *channels = instance->channels;
    int32_t pid = task->process->pid;
    KernelPidRecord record;
    if (kernel_ptable_get(channels->table, pid, &record)) return DARWIN_KERN_FAILURE;
    int64_t channel = kernel_channel_open_message(channels, pid, record.host);
    if (channel < 0) return DARWIN_KERN_NO_SPACE;
    task->process->darwin.channels = channels;
    task->process->darwin.memory_instance = instance;
    port->channel = (uint32_t)channel;
    port->channel_owner = pid;
    task->process->darwin.mach_poll_dirty = 1;
    return DARWIN_KERN_SUCCESS;
}

static uint32_t darwin_mach_import(DarwinAbiState *state, uint32_t channel, int once) {
    uint32_t name = darwin_receive_port(state, 0, 0, 0);
    DarwinPort *port = darwin_port(state, name);
    if (port) {
        port->kind = DARWIN_PORT_REMOTE;
        port->channel = channel;
        port->send_once_refs = once;
    }
    return name;
}

static void darwin_mach_forget_unreferenced(DarwinAbiState *state, DarwinPort *port) {
    if (port->kind != DARWIN_PORT_REMOTE || port->send_refs || port->send_once_refs) return;
    for (size_t i = 0; i < 3; ++i)
        if (state->registered_ports[i] == port->name) return;
    if (port->counted_sender && port->channel && state->channels)
        kernel_channel_sender_drop(state->channels, port->channel);
    state->free_port_hint = port->slot;
    *port = (DarwinPort){0};
}

static int darwin_mach_descriptor_count(const void *body, size_t size, uint32_t *count) {
    if (size < sizeof(*count)) return 0;
    memcpy(count, body, sizeof(*count));
    return *count <= MACH_CHANNEL_DESCRIPTORS &&
           sizeof(*count) + *count * sizeof(DarwinMachPortDescriptor) <= size;
}

static DarwinPort *darwin_mach_send_alias(DarwinAbiState *state, uint32_t channel) {
    for (size_t i = 0; i < state->port_slots; ++i) {
        DarwinPort *port = darwin_port_at(state, i);
        if (port->channel == channel && !port->send_once_refs) return port;
    }
    return NULL;
}

static uint32_t darwin_mach_import_send(DarwinAbiState *state, uint32_t channel) {
    DarwinPort *port = darwin_mach_send_alias(state, channel);
    if (port) {
        if (port->send_refs == UINT16_MAX) return 0;
        ++port->send_refs;
        return port->name;
    }
    uint32_t name = darwin_mach_import(state, channel, 0);
    if (name) {
        DarwinPort *p = darwin_port(state, name);
        p->send_refs = 1;
        if (state->channels) {
            p->counted_sender = 1;
            kernel_channel_sender_add(state->channels, channel);
        }
    }
    return name;
}

static int darwin_object_port(const DarwinPort *port) {
    return port->kind == DARWIN_PORT_SURFACE || port->kind == DARWIN_PORT_MEMORY_ENTRY ||
           port->kind == DARWIN_PORT_FILEPORT ||
           (port->kind == DARWIN_PORT_SEMAPHORE && kernel_object_valid(port->object));
}

static uint32_t darwin_import_object_port(DarwinAbiState *state, Instance *instance, KernelObjectId object) {
    KernelObjectKey key;
    if (!instance || kernel_object_key(instance->objects, object, &key) ||
        (key.kind != KERNEL_OBJECT_DARWIN_SURFACE && key.kind != KERNEL_OBJECT_DARWIN_MEMORY &&
         key.kind != KERNEL_OBJECT_DARWIN_FILEPORT && key.kind != KERNEL_OBJECT_DARWIN_SEMAPHORE)) return 0;
    for (size_t i = 0; i < state->port_slots; ++i) {
        DarwinPort *port = darwin_port_at(state, i);
        if (darwin_object_port(port) && kernel_object_same(port->object, object)) {
            if (port->send_refs == UINT16_MAX) return 0;
            ++port->send_refs;
            return port->name;
        }
    }
    if (kernel_object_darwin_memory_reference(instance->objects, object)) return 0;
    uint32_t name = darwin_receive_port(state, 0, 0, 0);
    if (!name) {
        kernel_object_receipt_drop(instance->objects, object);
        return 0;
    }
    DarwinPort *port = darwin_port(state, name);
    port->kind = key.kind == KERNEL_OBJECT_DARWIN_SURFACE ? DARWIN_PORT_SURFACE :
                 key.kind == KERNEL_OBJECT_DARWIN_MEMORY ? DARWIN_PORT_MEMORY_ENTRY :
                 key.kind == KERNEL_OBJECT_DARWIN_SEMAPHORE ? DARWIN_PORT_SEMAPHORE : DARWIN_PORT_FILEPORT;
    port->object = object;
    port->send_refs = 1;
    state->memory_instance = instance;
    return name;
}

static void darwin_object_port_drop(DarwinAbiState *state, DarwinPort *port) {
    kernel_object_receipt_drop(state->memory_instance->objects, port->object);
    *port = (DarwinPort){0};
    kernel_instance_reap_darwin_backings(state->memory_instance);
}

static int darwin_port_mod_refs(DarwinAbiState *state, const DarwinHost *darwin, const uint64_t args[6]);

// Private receive-right metadata in the shared Mach queue's descriptor padding.
static const uint32_t MACH_CHANNEL_SERVICE_RECEIVE = UINT32_C(0x80000000);
static const uint32_t MACH_CHANNEL_ENFORCE_REPLY = UINT32_C(0x40000000);
static const uint32_t MACH_CHANNEL_SERVICE_RETURN = UINT32_C(0x20000000);

static void darwin_deliver_no_senders(KernelTask *task, const DarwinHost *darwin,
                                      DarwinPort *port, uint32_t mscount) {
    if (!port || !port->no_senders_notify) return;
    DarwinAbiState *state = &task->process->darwin;
    uint32_t notify = port->no_senders_notify;
    port->no_senders_notify = 0;
    DarwinPort *target = darwin_port(state, notify);
    if (!target || target->kind != DARWIN_PORT_RECEIVE) return;
    DarwinMachPacket *packet = calloc(1, sizeof(*packet) + 12);
    if (!packet) return;
    packet->header = (DarwinMachHeader){
        .bits = MACH_MOVE_SEND_ONCE << 8,
        .size = sizeof(DarwinMachHeader) + 12,
        .local_port = target->name,
        .id = 70, // MACH_NOTIFY_NO_SENDERS
    };
    packet->body[4] = 1; // NDR_record
    memcpy(packet->body + 8, &mscount, sizeof(mscount));
    darwin_mach_enqueue(task, darwin, target, packet);
}

static void darwin_deliver_send_possible(KernelTask *task, const DarwinHost *darwin, DarwinPort *port) {
    if (!port || !port->send_possible_notify) return;
    DarwinAbiState *state = &task->process->darwin;
    uint32_t notify = port->send_possible_notify;
    port->send_possible_notify = 0;
    port->send_possible_armed = 0;
    DarwinPort *target = darwin_port(state, notify);
    if (!target || target->kind != DARWIN_PORT_RECEIVE) return;
    DarwinMachPacket *packet = calloc(1, sizeof(*packet) + 12);
    if (!packet) return;
    packet->header = (DarwinMachHeader){
        .bits = MACH_MOVE_SEND_ONCE << 8,
        .size = sizeof(DarwinMachHeader) + 12,
        .local_port = target->name,
        .id = 66, // MACH_NOTIFY_SEND_POSSIBLE
    };
    packet->body[4] = 1; // NDR_record
    memcpy(packet->body + 8, &port->name, sizeof(port->name));
    darwin_mach_enqueue(task, darwin, target, packet);
}

static void darwin_send_dead_name_msg(KernelTask *task, const DarwinHost *darwin, DarwinPort *port, uint32_t notify) {
    if (!port || !notify) return;
    DarwinAbiState *state = &task->process->darwin;
    DarwinPort *target = darwin_port(state, notify);
    if (!target) return;
    if (target->kind == DARWIN_PORT_RECEIVE) {
        DarwinMachPacket *packet = calloc(1, sizeof(*packet) + 12);
        if (!packet) return;
        // XNU ipc_notify_dead_name grants +1 dead-name uref for each local dead-name notification.
        if (port->kind == DARWIN_PORT_DEAD && port->dead_refs < UINT16_MAX) ++port->dead_refs;
        packet->header = (DarwinMachHeader){
            .bits = MACH_MOVE_SEND_ONCE << 8,
            .size = sizeof(DarwinMachHeader) + 12,
            .local_port = target->name,
            .id = 72, // MACH_NOTIFY_DEAD_NAME
        };
        packet->body[4] = 1; // NDR_record
        memcpy(packet->body + 8, &port->name, sizeof(port->name));
        darwin_mach_enqueue(task, darwin, target, packet);
    } else if (target->kind == DARWIN_PORT_REMOTE && target->channel && state->channels) {
        struct {
            DarwinMachEnvelope env;
            uint8_t ndr[8];
            uint32_t not_port;
        } msg = {
            .env = {.header = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = sizeof(DarwinMachHeader) + 12, .id = 72}},
            .ndr = {[4] = 1},
            .not_port = port->name,
        };
        KernelChannelPart part = {&msg, sizeof(msg)};
        (void)kernel_channel_try_send(state->channels, target->channel, &part, 1);
        if (target->send_once_refs) {
            --target->send_once_refs;
            darwin_mach_forget_unreferenced(state, target);
        }
    }
}

// Send-possible registration also watches for death, but queue space matters only
// after a failed nonblocking send. Arm before checking capacity to avoid missing a drain.
static void darwin_watch_writable(KernelTask *task, DarwinAbiState *state, int enable) {
    Instance *inst = task->process->instance;
    if (!inst || !inst->wake || !inst->events || state->channel_writable_armed == enable) return;
    if (enable) kernel_wake_arm(inst->wake, &inst->events->channel_writable);
    else kernel_wake_disarm(inst->wake, &inst->events->channel_writable);
    state->channel_writable_armed = enable;
}

static void darwin_sync_channel_notify_arm(KernelTask *task, DarwinAbiState *state) {
    Instance *inst = task && task->process ? task->process->instance : NULL;
    if (!inst || !inst->wake || !inst->events) return;
    if (state->notify_watch_count > 0) {
        if (!state->channel_notify_armed) {
            kernel_wake_arm(inst->wake, &inst->events->channel_notify);
            state->channel_notify_armed = 1;
        }
    } else if (state->channel_notify_armed) {
        kernel_wake_disarm(inst->wake, &inst->events->channel_notify);
        state->channel_notify_armed = 0;
    }
}

static void darwin_deliver_dead_name(KernelTask *task, const DarwinHost *darwin, DarwinPort *port) {
    if (!port || (!port->dead_name_notify && !port->send_possible_notify)) return;
    DarwinAbiState *state = &task->process->darwin;
    uint32_t dead_notify = port->dead_name_notify;
    uint32_t sp_notify = port->send_possible_notify;
    port->dead_name_notify = 0;
    port->send_possible_notify = 0;
    port->send_possible_armed = 0;
    if (port->counted_sender && port->channel && state->channels) {
        kernel_channel_sender_drop(state->channels, port->channel);
        port->counted_sender = 0;
    }
    if (port->kind == DARWIN_PORT_REMOTE) {
        port->kind = DARWIN_PORT_DEAD;
        uint32_t converted = port->send_refs + port->send_once_refs;
        port->dead_refs += converted ? converted : 1;
        port->send_refs = 0;
        port->send_once_refs = 0;
    }
    if (dead_notify) darwin_send_dead_name_msg(task, darwin, port, dead_notify);
    if (sp_notify && sp_notify != dead_notify) darwin_send_dead_name_msg(task, darwin, port, sp_notify);
}

static int darwin_port_request_notification(KernelTask *task, const DarwinHost *darwin, const uint64_t args[8]) {
    enum {
        MACH_NOTIFY_SEND_POSSIBLE = 0100 + 002,
        MACH_NOTIFY_PORT_DESTROYED = 0100 + 005,
        MACH_NOTIFY_NO_SENDERS = 0100 + 006,
        MACH_NOTIFY_DEAD_NAME = 0100 + 010,
        KERN_INVALID_VALUE = 18,
        KERN_INVALID_CAPABILITY = 20,
    };
    if (args[0] != DARWIN_TASK_SELF) return DARWIN_MACH_SEND_INVALID_DEST;
    uint32_t msgid = (uint32_t)args[2];
    if (msgid != MACH_NOTIFY_PORT_DESTROYED && msgid != MACH_NOTIFY_SEND_POSSIBLE &&
        msgid != MACH_NOTIFY_NO_SENDERS && msgid != MACH_NOTIFY_DEAD_NAME)
        return DARWIN_KERN_NOT_SUPPORTED;
    if (msgid != MACH_NOTIFY_NO_SENDERS && msgid != MACH_NOTIFY_DEAD_NAME &&
        msgid != MACH_NOTIFY_SEND_POSSIBLE && (uint32_t)args[3])
        return KERN_INVALID_VALUE;
    uint32_t notify = (uint32_t)args[4], name = (uint32_t)args[1], disposition = (uint32_t)args[5];
    if (disposition != MACH_MAKE_SEND_ONCE && disposition != MACH_MOVE_SEND_ONCE)
        return DARWIN_MACH_SEND_INVALID_DEST;
    if (notify == UINT32_MAX) return KERN_INVALID_CAPABILITY;
    DarwinAbiState *state = &task->process->darwin;
    DarwinPort *port = darwin_port(state, name);
    if (!port) return DARWIN_KERN_INVALID_NAME;
    const GuestMemory *memory = task->process->memory;
    if (guest_memory_prefix(memory, (GuestAddress){args[6]}, sizeof(uint32_t), GUEST_WRITE) != sizeof(uint32_t))
        return DARWIN_KERN_INVALID_ADDRESS;
    if (msgid == MACH_NOTIFY_SEND_POSSIBLE || msgid == MACH_NOTIFY_NO_SENDERS || msgid == MACH_NOTIFY_DEAD_NAME) {
        if (msgid == MACH_NOTIFY_DEAD_NAME ? (!port->send_refs && port->kind != DARWIN_PORT_DEAD)
            : msgid == MACH_NOTIFY_SEND_POSSIBLE ? !port->send_refs : port->kind != DARWIN_PORT_RECEIVE)
            return DARWIN_KERN_INVALID_RIGHT;
        DarwinPort *target = notify ? darwin_port(state, notify) : NULL;
        if (notify && (!target ||
            (disposition == MACH_MAKE_SEND_ONCE ? target->kind != DARWIN_PORT_RECEIVE : !target->send_once_refs)))
            return DARWIN_KERN_INVALID_RIGHT;
        const uint32_t previous = msgid == MACH_NOTIFY_DEAD_NAME ? port->dead_name_notify
            : msgid == MACH_NOTIFY_NO_SENDERS ? port->no_senders_notify
            : port->send_possible_notify;
        if (guest_copy_out(memory, args[6], &previous, sizeof(previous))) return DARWIN_KERN_INVALID_ADDRESS;
        if (previous) {
            DarwinPort *prev_port = darwin_port(state, previous);
            if (prev_port && prev_port->kind == DARWIN_PORT_RECEIVE && prev_port->send_once_refs < UINT16_MAX)
                ++prev_port->send_once_refs;
        }
        if (msgid == MACH_NOTIFY_DEAD_NAME) {
            port->dead_name_notify = notify;
            if (notify) {
                ++state->notify_watch_count;
                state->mach_poll_dirty = 1;
                darwin_sync_channel_notify_arm(task, state);
            }
            if (notify && (port->kind == DARWIN_PORT_DEAD ||
                           (port->kind == DARWIN_PORT_REMOTE && port->channel && state->channels &&
                            kernel_channel_is_dead(state->channels, port->channel))))
                darwin_deliver_dead_name(task, darwin, port);
        } else if (msgid == MACH_NOTIFY_NO_SENDERS) {
            port->no_senders_notify = notify;
            port->no_senders_sync = (uint32_t)args[3];
            if (notify) state->mach_poll_dirty = 1;
            uint32_t mscount = 0;
            if (notify && !port->send_refs && !port->message_count && port->channel && state->channels &&
                !kernel_channel_ready(state->channels, port->channel) &&
                kernel_channel_no_senders(state->channels, port->channel, &mscount))
                darwin_deliver_no_senders(task, darwin, port, mscount);
        } else if (msgid == MACH_NOTIFY_SEND_POSSIBLE) {
            port->send_possible_notify = notify;
            port->send_possible_armed = 0;
            if (notify) {
                ++state->notify_watch_count;
                state->mach_poll_dirty = 1;
                darwin_sync_channel_notify_arm(task, state);
            }
            if (notify && (port->kind == DARWIN_PORT_DEAD ||
                           (port->kind == DARWIN_PORT_REMOTE && port->channel && state->channels &&
                            kernel_channel_is_dead(state->channels, port->channel)))) {
                darwin_deliver_dead_name(task, darwin, port);
            } else if (notify && (uint32_t)args[3] &&
                       (!port->channel || !state->channels || kernel_channel_can_send(state->channels, port->channel))) {
                darwin_deliver_send_possible(task, darwin, port);
            }
        }
        if (target && disposition == MACH_MOVE_SEND_ONCE && target->kind != DARWIN_PORT_REMOTE) {
            --target->send_once_refs;
            darwin_mach_forget_unreferenced(state, target);
        }
        return DARWIN_KERN_SUCCESS;
    }
    unsigned type = port->options & DARWIN_MPO_PORT_TYPE;
    if (port->kind != DARWIN_PORT_RECEIVE || port->receiver || port->timer ||
        (port->options & DARWIN_MPO_IMMOVABLE_RECEIVE) || name == task->darwin.special_reply_port ||
        (type && (type != DARWIN_MPO_SERVICE_PORT || !darwin_manages_service_ports(task))))
        return DARWIN_KERN_INVALID_RIGHT;

    DarwinPort *target = notify ? darwin_port(state, notify) : NULL;
    if (notify && (!target || target == port ||
        (disposition == MACH_MAKE_SEND_ONCE ? target->kind != DARWIN_PORT_RECEIVE : !target->send_once_refs)))
        return DARWIN_KERN_INVALID_RIGHT;
    if (target && type == DARWIN_MPO_SERVICE_PORT && target->kind != DARWIN_PORT_RECEIVE)
        return DARWIN_KERN_INVALID_RIGHT;
    int error = darwin_mach_export(task, port);
    if (!error && target) error = darwin_mach_export(task, target);
    if (error) return error;
    const uint32_t previous = 0;
    if (guest_copy_out(memory, args[6], &previous, sizeof(previous))) return DARWIN_KERN_INVALID_ADDRESS;

    DarwinMachEnvelope envelope = {.header = {.bits = 0x80000000u | (MACH_MOVE_SEND_ONCE << 8),
        .size = sizeof(DarwinMachHeader) + sizeof(uint32_t) + sizeof(DarwinMachPortDescriptor),
        .id = MACH_NOTIFY_PORT_DESTROYED}};
    const uint32_t count = 1;
    DarwinMachPortDescriptor right = {.name = port->channel, .pad = port->queue_limit, .disposition = MACH_MOVE_RECEIVE};
    if (port->options & DARWIN_MPO_ENFORCE_REPLY_PORT) right.pad |= MACH_CHANNEL_ENFORCE_REPLY;
    if (type == DARWIN_MPO_SERVICE_PORT) {
        right.pad |= MACH_CHANNEL_SERVICE_RECEIVE | MACH_CHANNEL_SERVICE_RETURN;
        if (port->options & DARWIN_MPO_CONTEXT_AS_GUARD) {
            envelope.backup_name = port->name;
            envelope.backup_guard = port->guard;
        }
    }
    unsigned char packet[sizeof(envelope) + sizeof(count) + sizeof(right)];
    _Static_assert(sizeof(packet) <= KERNEL_CHANNEL_BACKUP_MAX, "receive backup fits in its channel record");
    memcpy(packet, &envelope, sizeof(envelope));
    memcpy(packet + sizeof(envelope), &count, sizeof(count));
    memcpy(packet + sizeof(envelope) + sizeof(count), &right, sizeof(right));
    error = kernel_channel_set_backup(state->channels, port->channel, target ? target->channel : 0,
                                      packet, sizeof(packet));
    if (error) return error == -LINUX_EBUSY ? DARWIN_KERN_FAILURE : DARWIN_KERN_INVALID_RIGHT;
    if (target && disposition == MACH_MOVE_SEND_ONCE) {
        --target->send_once_refs;
        darwin_mach_forget_unreferenced(state, target);
    }
    return DARWIN_KERN_SUCCESS;
}

// A task name denotes one port within the receiving space. Neither PID reuse
// nor distinct identity tokens may collapse into an existing send right.
static DarwinPort *darwin_task_send_right(DarwinAbiState *state, uint32_t kind, int32_t pid, uint64_t identity) {
    if (kind == DARWIN_PORT_TASK_NAME && identity) {
        for (size_t i = 0; i < state->port_slots; ++i) {
            DarwinPort *port = darwin_port_at(state, i);
            if (port->kind != kind || !port->send_refs || port->watch_pid != pid ||
                port->watch_identity != identity) continue;
            if (port->send_refs == UINT16_MAX) return NULL;
            ++port->send_refs;
            return port;
        }
    }
    uint32_t name = darwin_receive_port(state, 0, 0, 0);
    if (!name) return NULL;
    DarwinPort *port = darwin_port(state, name);
    port->kind = kind;
    port->watch_pid = pid;
    port->watch_identity = identity;
    port->send_refs = 1;
    return port;
}

static void darwin_task_send_rollback(DarwinPort *port) {
    if (!--port->send_refs) *port = (DarwinPort){0};
}

static int darwin_mach_copyout_channel(KernelTask *task, const DarwinHost *darwin, uint32_t carrier, DarwinMachPacket *packet,
                                       uint64_t address, uint32_t padded, const uint32_t *trailer) {
    enum { MACH_DEAD = UINT32_MAX };
    uint32_t count;
    size_t length = packet->header.size - sizeof(packet->header);
    if (!darwin_mach_descriptor_count(packet->body, length, &count)) return MACH_RECEIVE_INVALID_DATA;
    DarwinAbiState *state = &task->process->darwin;
    unsigned char *body = malloc(padded);
    if (!body) return DARWIN_KERN_NO_SPACE;
    memcpy(body, packet->body, padded);
    uint32_t imported[MACH_CHANNEL_DESCRIPTORS], imports = 0;
    uint32_t self_right = 0;
    uint32_t imported_once[MACH_CHANNEL_DESCRIPTORS], imports_once = 0;
    uint32_t handles[MACH_CHANNEL_DESCRIPTORS];
    struct { uint32_t name, metadata; } received[MACH_CHANNEL_DESCRIPTORS];
    size_t receives = 0;
    int result = DARWIN_KERN_SUCCESS;
    size_t offset = sizeof(count);
    for (uint32_t i = 0; i < count; ++i) {
        if (offset + sizeof(DarwinMachPortDescriptor) > length) {
            result = MACH_RECEIVE_INVALID_DATA;
            break;
        }
        unsigned char *at = body + offset;
        uint8_t dtype = at[11];
        if (dtype == 1 || dtype == 3) { // MACH_MSG_OOL_DESCRIPTOR / MACH_MSG_OOL_VOLATILE_DESCRIPTOR
            if (offset + sizeof(DarwinMachOolDescriptor) > length) {
                result = MACH_RECEIVE_INVALID_DATA;
                break;
            }
            DarwinMachOolDescriptor ool;
            memcpy(&ool, at, sizeof(ool));
            if (ool.size) {
                uint32_t obj_idx = (uint32_t)ool.address;
                Instance *instance = task->process->instance;
                KernelObjectKey key;
                if (obj_idx >= packet->objects.count || !instance || !instance->fetch_handle ||
                    !darwin->map_shared_object ||
                    kernel_object_key(instance->objects, packet->objects.ids[obj_idx], &key) ||
                    key.kind != KERNEL_OBJECT_DARWIN_MEMORY) {
                    result = MACH_RECEIVE_INVALID_DATA;
                    break;
                }
                int64_t handle;
                if (instance->fetch_handle(instance, (int64_t)key.key[0], 0, &handle)) {
                    result = MACH_RECEIVE_INVALID_DATA;
                    break;
                }
                const MmSource source = {.host_file = handle, .writable = 1, .object = key};
                int64_t mapped = darwin->map_shared_object(&source, 0, key.key[1], DARWIN_PROT_DEFAULT);
                host_memory_close(handle);
                if (mapped < 0) {
                    result = DARWIN_KERN_NO_SPACE;
                    break;
                }
                ool.address = (uint64_t)mapped;
            } else {
                ool.address = 0;
            }
            ool.deallocate = 1;
            ool.copy = 0;
            memcpy(at, &ool, sizeof(ool));
            offset += sizeof(ool);
            continue;
        }
        if (dtype == 2) { // MACH_MSG_OOL_PORTS_DESCRIPTOR
            if (offset + sizeof(DarwinMachOolDescriptor) > length) {
                result = MACH_RECEIVE_INVALID_DATA;
                break;
            }
            DarwinMachOolDescriptor ool;
            memcpy(&ool, at, sizeof(ool));
            if (ool.size) {
                uint32_t obj_idx = (uint32_t)ool.address;
                Instance *instance = task->process->instance;
                KernelObjectKey key;
                if (obj_idx >= packet->objects.count || !instance || !instance->fetch_handle ||
                    !darwin->map_shared_object ||
                    kernel_object_key(instance->objects, packet->objects.ids[obj_idx], &key) ||
                    key.kind != KERNEL_OBJECT_DARWIN_MEMORY ||
                    (uint64_t)ool.size * sizeof(uint32_t) > key.key[1]) {
                    result = MACH_RECEIVE_INVALID_DATA;
                    break;
                }
                int64_t handle;
                if (instance->fetch_handle(instance, (int64_t)key.key[0], 0, &handle)) {
                    result = MACH_RECEIVE_INVALID_DATA;
                    break;
                }
                uint32_t *ports = host_memory_map(handle, key.key[1]);
                if (!ports) {
                    host_memory_close(handle);
                    result = DARWIN_KERN_NO_SPACE;
                    break;
                }
                int is_so = ool.pad == MACH_MOVE_SEND_ONCE;
                for (uint32_t k = 0; k < ool.size; ++k) {
                    uint32_t ch = ports[k];
                    if (!ch || ch == MACH_DEAD) continue;
                    if (kernel_channel_aborted(state->channels, ch)) {
                        ports[k] = MACH_DEAD;
                    } else {
                        uint32_t name = is_so ? darwin_mach_import(state, ch, 1) : darwin_mach_import_send(state, ch);
                        if (!name) {
                            result = DARWIN_KERN_NO_SPACE;
                            break;
                        }
                        ports[k] = name;
                    }
                }
                host_memory_unmap(ports, key.key[1]);
                if (result) {
                    host_memory_close(handle);
                    break;
                }
                const MmSource source = {.host_file = handle, .writable = 1, .object = key};
                int64_t mapped = darwin->map_shared_object(&source, 0, key.key[1], DARWIN_PROT_DEFAULT);
                host_memory_close(handle);
                if (mapped < 0) {
                    result = DARWIN_KERN_NO_SPACE;
                    break;
                }
                ool.address = (uint64_t)mapped;
            } else {
                ool.address = 0;
            }
            ool.deallocate = 1;
            ool.copy = 0;
            memcpy(at, &ool, sizeof(ool));
            offset += sizeof(ool);
            continue;
        }
        if (dtype == 4) { // MACH_MSG_GUARDED_PORT_DESCRIPTOR
            if (offset + sizeof(DarwinMachGuardedPortDescriptor) > length) {
                result = MACH_RECEIVE_INVALID_DATA;
                break;
            }
            DarwinMachGuardedPortDescriptor guarded;
            memcpy(&guarded, at, sizeof(guarded));
            if (guarded.disposition != MACH_MOVE_SEND && guarded.disposition != MACH_MOVE_SEND_ONCE &&
                guarded.disposition != MACH_MOVE_RECEIVE) {
                result = MACH_RECEIVE_INVALID_DATA;
                break;
            }
            if (guarded.disposition == MACH_MOVE_RECEIVE && guarded.name && guarded.name != MACH_DEAD) {
                DarwinPort *alias = darwin_mach_send_alias(state, guarded.name);
                if (alias && alias->kind != DARWIN_PORT_REMOTE) {
                    result = MACH_RECEIVE_INVALID_DATA;
                    break;
                }
                uint32_t name = alias ? alias->name : darwin_mach_import(state, guarded.name, 0);
                if (!name) {
                    result = DARWIN_KERN_NO_SPACE;
                    break;
                }
                handles[receives] = guarded.name;
                received[receives].name = name;
                received[receives++].metadata = (uint32_t)guarded.context;
                guarded.name = name;
            } else if (guarded.disposition == MACH_MOVE_SEND_ONCE && guarded.name && guarded.name != MACH_DEAD) {
                if (kernel_channel_aborted(state->channels, guarded.name)) guarded.name = MACH_DEAD;
                else {
                    guarded.name = darwin_mach_import(state, guarded.name, 1);
                    if (!guarded.name) {
                        result = DARWIN_KERN_NO_SPACE;
                        break;
                    }
                    imported_once[imports_once++] = guarded.name;
                }
            } else if (guarded.name && guarded.name != MACH_DEAD) {
                if (kernel_channel_aborted(state->channels, guarded.name)) guarded.name = MACH_DEAD;
                else {
                    guarded.name = darwin_mach_import_send(state, guarded.name);
                    if (!guarded.name) {
                        result = DARWIN_KERN_NO_SPACE;
                        break;
                    }
                    imported[imports++] = guarded.name;
                }
            }
            guarded.context = 0;
            memcpy(at, &guarded, sizeof(guarded));
            offset += sizeof(guarded);
            continue;
        }
        DarwinMachPortDescriptor descriptor;
        memcpy(&descriptor, at, sizeof(descriptor));
        offset += sizeof(descriptor);
        if (descriptor.type == MACH_CHANNEL_IOKIT && descriptor.disposition == MACH_MOVE_SEND) {
            uint32_t name = darwin_iokit_import_port(state, darwin, (uint16_t)descriptor.name);
            if (!name) {
                result = DARWIN_KERN_NO_SPACE;
                break;
            }
            imported[imports++] = name;
            descriptor.name = name;
            descriptor.type = 0;
            memcpy(at, &descriptor, sizeof(descriptor));
            continue;
        }
        if ((descriptor.type == MACH_CHANNEL_TASK_SELF || descriptor.type == MACH_CHANNEL_TASK_NAME ||
             descriptor.type == MACH_CHANNEL_TASK_ID_TOKEN ||
             descriptor.type == MACH_CHANNEL_AUDIT_SESSION) &&
            descriptor.disposition == MACH_MOVE_SEND) {
            uint32_t kind = descriptor.type == MACH_CHANNEL_AUDIT_SESSION ? DARWIN_PORT_AUDIT_SESSION :
                            descriptor.type == MACH_CHANNEL_TASK_ID_TOKEN ? DARWIN_PORT_TASK_ID_TOKEN : DARWIN_PORT_TASK_NAME;
            int32_t pid = (int32_t)descriptor.name;
            uint64_t identity = 0;
            int direct = 0;
            if (kind != DARWIN_PORT_AUDIT_SESSION) {
                KernelProcessTable *table = kernel_cred_table(task->process);
                KernelPidRecord rec;
                if (table && !kernel_ptable_darwin_pidinfo(table, task->process->pid, pid, 0, NULL, &rec)) {
                    identity = rec.identity;
                    direct = descriptor.type == MACH_CHANNEL_TASK_SELF && pid > 0 &&
                             packet->audit[5] == (uint32_t)pid && packet->audit[7] == kernel_darwin_process_version(&rec);
                }
            }
            DarwinPort *tp = darwin_task_send_right(state, kind, pid, identity);
            if (!tp) {
                result = DARWIN_KERN_NO_SPACE;
                break;
            }
            if (direct) self_right = tp->name;
            imported[imports++] = tp->name;
            descriptor.name = tp->name;
            descriptor.type = 0;
            memcpy(at, &descriptor, sizeof(descriptor));
            continue;
        }
        if (descriptor.type == MACH_CHANNEL_OBJECT && descriptor.disposition == MACH_MOVE_SEND) {
            if (descriptor.name >= packet->objects.count) {
                result = MACH_RECEIVE_INVALID_DATA;
                break;
            }
            descriptor.name = darwin_import_object_port(state, task->process->instance, packet->objects.ids[descriptor.name]);
            if (!descriptor.name) {
                result = DARWIN_KERN_NO_SPACE;
                break;
            }
            imported[imports++] = descriptor.name;
            descriptor.type = 0;
            memcpy(at, &descriptor, sizeof(descriptor));
            continue;
        }
        if (descriptor.type || (descriptor.disposition != MACH_MOVE_SEND &&
                                descriptor.disposition != MACH_MOVE_SEND_ONCE &&
                                descriptor.disposition != MACH_MOVE_RECEIVE)) {
            result = MACH_RECEIVE_INVALID_DATA;
            break;
        }
        if (descriptor.disposition == MACH_MOVE_RECEIVE && descriptor.name && descriptor.name != MACH_DEAD) {
            DarwinPort *alias = darwin_mach_send_alias(state, descriptor.name);
            if (alias && alias->kind != DARWIN_PORT_REMOTE) {
                result = MACH_RECEIVE_INVALID_DATA;
                break;
            }
            if ((descriptor.pad & MACH_CHANNEL_SERVICE_RETURN) &&
                (!darwin_manages_service_ports(task) ||
                 (packet->backup_name && (!alias || alias->name != packet->backup_name)))) {
                result = MACH_RECEIVE_INVALID_DATA;
                break;
            }
            uint32_t name = alias ? alias->name : darwin_mach_import(state, descriptor.name, 0);
            if (!name) {
                result = DARWIN_KERN_NO_SPACE;
                break;
            }
            handles[receives] = descriptor.name;
            received[receives].name = name;
            received[receives++].metadata = descriptor.pad;
            descriptor.name = name;
        } else if (descriptor.disposition == MACH_MOVE_SEND_ONCE && descriptor.name && descriptor.name != MACH_DEAD) {
            if (kernel_channel_aborted(state->channels, descriptor.name)) descriptor.name = MACH_DEAD;
            else {
                descriptor.name = darwin_mach_import(state, descriptor.name, 1);
                if (!descriptor.name) {
                    result = DARWIN_KERN_NO_SPACE;
                    break;
                }
                imported_once[imports_once++] = descriptor.name;
            }
        } else if (descriptor.name && descriptor.name != MACH_DEAD) {
            if (kernel_channel_aborted(state->channels, descriptor.name)) descriptor.name = MACH_DEAD;
            else {
                descriptor.name = darwin_mach_import_send(state, descriptor.name);
                if (!descriptor.name) {
                    result = DARWIN_KERN_NO_SPACE;
                    break;
                }
                imported[imports++] = descriptor.name;
            }
        }
        descriptor.pad = 0;
        memcpy(at, &descriptor, sizeof(descriptor));
    }
    const GuestMemory *memory = task->process->memory;
    if (!result && (guest_copy_out(memory, address, &packet->header, sizeof(packet->header)) ||
        guest_copy_out(memory, address + sizeof(packet->header), body, padded) ||
        guest_copy_out(memory, address + sizeof(packet->header) + padded, trailer, trailer[1])))
        result = MACH_RECEIVE_INVALID_DATA;
    if (!result && receives && kernel_channel_claim_moves(state->channels, carrier, handles, receives))
        result = MACH_RECEIVE_INVALID_DATA;
    if (result) {
        while (imports) {
            uint64_t drop[6] = {DARWIN_TASK_SELF, imported[--imports], 0, UINT32_MAX};
            darwin_port_mod_refs(state, darwin, drop);
        }
        while (imports_once) {
            uint64_t drop[6] = {DARWIN_TASK_SELF, imported_once[--imports_once], 2, UINT32_MAX};
            darwin_port_mod_refs(state, darwin, drop);
        }
        for (size_t i = 0; i < receives; ++i) {
            DarwinPort *port = darwin_port(state, received[i].name);
            if (port) darwin_mach_forget_unreferenced(state, port);
        }
    } else {
        // No new authority on a failed copyout, including a reused name.
        if (self_right) {
            DarwinPort *port = darwin_port(state, self_right);
            if (port) port->task_policy_version = packet->audit[7];
        }
        for (size_t i = 0; i < receives; ++i) {
            DarwinPort *port = darwin_port(state, received[i].name);
            port->kind = DARWIN_PORT_RECEIVE;
            port->channel_owner = task->process->pid;
            state->mach_poll_dirty = 1;
            port->queue_limit = received[i].metadata &
                ~(MACH_CHANNEL_SERVICE_RECEIVE | MACH_CHANNEL_ENFORCE_REPLY | MACH_CHANNEL_SERVICE_RETURN);
            port->options = (received[i].metadata & MACH_CHANNEL_ENFORCE_REPLY) ? DARWIN_MPO_ENFORCE_REPLY_PORT : 0;
            if (received[i].metadata & MACH_CHANNEL_SERVICE_RECEIVE) {
                port->options |= DARWIN_MPO_SERVICE_PORT;
                if (!(received[i].metadata & MACH_CHANNEL_SERVICE_RETURN)) port->options |= DARWIN_MPO_IMMOVABLE_RECEIVE;
                // The returned service right regains its original manager's strict guard.
                if ((received[i].metadata & MACH_CHANNEL_SERVICE_RETURN) && packet->backup_name) {
                    port->options |= DARWIN_MPO_CONTEXT_AS_GUARD | DARWIN_MPO_STRICT;
                    port->guard = packet->backup_guard;
                }
            }
        }
    }
    free(body);
    return result;
}

static void darwin_hid_poll(KernelTask *task, const DarwinHost *darwin);
static void darwin_process_remote_maps(KernelTask *task, const DarwinHost *darwin);

static void darwin_rebuild_active_channel_ports(DarwinAbiState *state, int32_t pid) {
    state->active_channel_count = 0;
    for (size_t i = 0; i < state->port_slots; ++i) {
        const DarwinPort *port = darwin_port_at(state, i);
        if (port->channel_owner != pid && !port->dead_name_notify && !port->send_possible_notify &&
            !port->send_possible_armed && !port->no_senders_notify)
            continue;
        if (state->active_channel_count == state->active_channel_cap) {
            size_t next_cap = state->active_channel_cap ? state->active_channel_cap * 2 : 32;
            uint32_t *next = realloc(state->active_channel_ports, next_cap * sizeof(*next));
            if (!next) return;
            state->active_channel_ports = next;
            state->active_channel_cap = next_cap;
        }
        assert(state->active_channel_ports); // count < capacity: it was allocated
        state->active_channel_ports[state->active_channel_count++] = (uint32_t)i;
    }
}

void kernel_darwin_poll_mach(KernelTask *task, const DarwinHost *darwin) {
    DarwinAbiState *state = &task->process->darwin;
    darwin_process_remote_maps(task, darwin);
    if (!state->channels) return;
    if (state->polling_mach) {
        state->poll_mach_again = 1;
        state->mach_poll_dirty = 1;
        return;
    }
    if (state->hid_queues[0].queue_addr || state->hid_queues[1].queue_addr || state->hid_queues[2].queue_addr)
        darwin_hid_poll(task, darwin);
    uint64_t pseq = kernel_channels_pid_activity_seq(state->channels, task->process->pid) + 1;
    uint64_t nseq = state->notify_watch_count ? (kernel_channels_notify_seq(state->channels) + 1) : 0;
    if (!state->mach_poll_dirty && !state->mach_refill && pseq == state->last_mach_poll_seq && nseq == state->last_mach_notify_seq) return;
    state->polling_mach = 1;
    unsigned char *message = state->poll_mach_buf;
    size_t capacity = sizeof(DarwinMachEnvelope) + MACH_MESSAGE_MAX;
    const int32_t self_pid = task->process->pid;
    do {
        state->poll_mach_again = 0;
        if (state->mach_poll_dirty || !state->active_channel_ports)
            darwin_rebuild_active_channel_ports(state, self_pid);
        pseq = kernel_channels_pid_activity_seq(state->channels, self_pid) + 1;
        nseq = state->notify_watch_count ? (kernel_channels_notify_seq(state->channels) + 1) : 0;
        state->mach_poll_dirty = 0;
        state->mach_refill = 0;
        state->last_mach_poll_seq = pseq;
        state->last_mach_notify_seq = nseq;
        uint32_t watches = 0;
        int waiting_for_space = 0;
        size_t out_idx = 0;
        const size_t scan_count = state->active_channel_ports ? state->active_channel_count : state->port_slots;
        for (size_t idx = 0; idx < scan_count; ++idx) {
            size_t i = state->active_channel_ports ? state->active_channel_ports[idx] : idx;
            if (i >= state->port_slots) continue;
            DarwinPort *port = darwin_port_at(state, i);
            const int still_active = (port->channel_owner == self_pid || port->dead_name_notify ||
                                      port->send_possible_notify || port->send_possible_armed ||
                                      port->no_senders_notify);
            if (!still_active) continue;
            if (state->active_channel_ports) state->active_channel_ports[out_idx++] = (uint32_t)i;
            if (!port->channel && !port->send_possible_armed) continue;
            if ((port->dead_name_notify || port->send_possible_notify) && port->kind == DARWIN_PORT_REMOTE && port->channel) {
                if (kernel_channel_is_dead(state->channels, port->channel)) {
                    darwin_deliver_dead_name(task, darwin, port);
                    continue;
                }
                ++watches;
            }
            if (port->send_possible_notify && port->send_possible_armed) {
                darwin_watch_writable(task, state, 1);
                if (!port->channel || kernel_channel_can_send(state->channels, port->channel)) {
                    darwin_deliver_send_possible(task, darwin, port);
                } else {
                    waiting_for_space = 1;
                    ++watches;
                }
            }
            uint32_t mscount = 0;
            if (port->no_senders_notify && port->kind == DARWIN_PORT_RECEIVE && !port->send_refs &&
                !port->message_count && port->channel &&
                !kernel_channel_ready(state->channels, port->channel) &&
                kernel_channel_no_senders(state->channels, port->channel, &mscount)) {
                darwin_deliver_no_senders(task, darwin, port, mscount);
                continue;
            }
            // XNU allows send-once replies to bypass MACH_PORT_QLIMIT_ZERO (0).
            uint32_t limit = port->queue_limit ? port->queue_limit : 1;
            if (port->channel_owner != task->process->pid || port->message_count >= limit ||
                !kernel_channel_may_receive(state->channels, port->channel)) continue;
            if (!message) {
                message = malloc(capacity);
                state->poll_mach_buf = message;
            }
            if (!message) {
                state->poll_mach_again = 0;
                break;
            }
            uint32_t saved_name = port->name;
            uint32_t saved_channel = port->channel;
            int32_t self_pid = task->process->pid;
            // The nonblocking receive below does the definitive check under the
            // lock. After draining the last packet, skip a final empty receive.
            do {
                KernelChannelObjects objects = {0};
                uint64_t sequence;
                int64_t length = kernel_channel_receive_tracked(state->channels, port->channel, message,
                                                                 capacity, task, &objects, &sequence);
                if (length < (int64_t)sizeof(DarwinMachEnvelope)) {
                    darwin_mach_release_objects(state, &objects);
                    if (length == -LINUX_EINVAL) kernel_instance_reap_darwin_backings(state->memory_instance);
                    break;
                }
                DarwinMachEnvelope envelope;
                memcpy(&envelope, message, sizeof(envelope));
                size_t body = (size_t)length - sizeof(envelope);
                if (objects.count) state->memory_instance = task->process->instance;
                if (envelope.header.size != sizeof(DarwinMachHeader) + body) {
                    if (envelope.header.bits & 0x80000000u)
                        darwin_mach_discard_moves(state, port->channel, message + sizeof(envelope), body);
                    darwin_mach_release_objects(state, &objects);
                    continue;
                }
                DarwinMachPacket *packet = calloc(1, sizeof(*packet) + ((body + 3) & ~(size_t)3));
                if (!packet) {
                    if (envelope.header.bits & 0x80000000u)
                        darwin_mach_discard_moves(state, port->channel, message + sizeof(envelope), body);
                    darwin_mach_release_objects(state, &objects);
                    state->poll_mach_again = 0;
                    break;
                }
                packet->from_channel = 1;
                packet->record_sequence = sequence;
                packet->objects = objects;
                packet->header = envelope.header;
                packet->header.local_port = port->name;
                if (envelope.reply_channel) {
                    int reply_so = (envelope.header.bits & 255u) == MACH_MOVE_SEND_ONCE;
                    packet->header.remote_port = reply_so
                        ? darwin_mach_import(state, envelope.reply_channel, 1)
                        : darwin_mach_import_send(state, envelope.reply_channel);
                    if (!packet->header.remote_port) {
                        if (envelope.header.bits & 0x80000000u)
                            darwin_mach_discard_moves(state, port->channel, message + sizeof(envelope), body);
                        darwin_mach_release_objects(state, &objects);
                        free(packet);
                        state->poll_mach_again = 0;
                        break;
                    }
                }
                memcpy(packet->audit, envelope.audit, sizeof(packet->audit));
                packet->backup_name = envelope.backup_name;
                packet->backup_guard = envelope.backup_guard;
                memcpy(packet->body, message + sizeof(envelope), body);
                if (envelope.header.bits & 0x80000000u)
                    darwin_mach_stage_moves(state, port->channel, packet->body, body);
                darwin_mach_enqueue(task, darwin, port, packet);
                // darwin_mach_enqueue -> workqueue spawn_worker can drop/reacquire abi_lock;
                // re-verify the port slot was not destroyed or reassigned while unlocked.
                if (port->name != saved_name || port->channel != saved_channel || port->channel_owner != self_pid)
                    break;
            } while (port->message_count < limit && kernel_channel_may_receive(state->channels, port->channel));
        }
        if (state->active_channel_ports) state->active_channel_count = out_idx;
        // A worker spawn may have dropped the ABI lock and armed another port.
        if (!waiting_for_space && !state->mach_poll_dirty) darwin_watch_writable(task, state, 0);
        state->notify_watch_count = watches;
        darwin_sync_channel_notify_arm(task, state);
    } while (state->poll_mach_again);
    state->polling_mach = 0;
}

typedef struct {
    DarwinPort *receive[MACH_CHANNEL_DESCRIPTORS];
    DarwinPort *send[MACH_CHANNEL_DESCRIPTORS];
    DarwinPort *send_once[MACH_CHANNEL_DESCRIPTORS];
    KernelChannelObjects objects;
    KernelObjectId ool_created[MACH_CHANNEL_DESCRIPTORS];
    uint32_t receives, sends, send_onces, ool_count;
    uint32_t desc_reply_channel;
} DarwinMachMoves;

static int darwin_mach_copyin_channel(KernelTask *task, DarwinPort *destination, unsigned destination_disposition,
                                      int32_t msg_id, void *body, size_t length, DarwinMachMoves *moves) {
    uint32_t count;
    if (!darwin_mach_descriptor_count(body, length, &count)) return MACH_SEND_INVALID_DATA;
    DarwinAbiState *state = &task->process->darwin;
    const GuestMemory *memory = task->process->memory;
    Instance *instance = task->process->instance;
    size_t offset = sizeof(count);
    for (uint32_t i = 0; i < count; ++i) {
        if (offset + sizeof(DarwinMachPortDescriptor) > length) return MACH_SEND_INVALID_DATA;
        unsigned char *at = (unsigned char *)body + offset;
        uint8_t dtype = at[11];
        if (dtype == 1 || dtype == 3) { // MACH_MSG_OOL_DESCRIPTOR / MACH_MSG_OOL_VOLATILE_DESCRIPTOR
            if (offset + sizeof(DarwinMachOolDescriptor) > length) return MACH_SEND_INVALID_DATA;
            if (moves->objects.count >= MACH_CHANNEL_DESCRIPTORS) return MACH_SEND_INVALID_RIGHT;
            DarwinMachOolDescriptor ool;
            memcpy(&ool, at, sizeof(ool));
            if (ool.size) {
                if (!instance || ool.size > (64u << 20)) return MACH_SEND_INVALID_DATA;
                const uint64_t page = memory->page_size;
                uint64_t alloc_size = ((uint64_t)ool.size + page - 1) & ~(page - 1);
                int64_t handle;
                if (host_memory_create(alloc_size, &handle)) return DARWIN_KERN_NO_SPACE;
                void *view = host_memory_map(handle, alloc_size);
                int err = view ? host_memory_grow(handle, view, 0, alloc_size) : -LINUX_ENOMEM;
                if (!err && guest_copy_in(memory, ool.address, view, ool.size)) err = -LINUX_EFAULT;
                if (view) host_memory_unmap(view, alloc_size);
                KernelObjectKey source_obj;
                KernelObjectId obj_id = {0};
                if (!err) err = kernel_instance_register_darwin_backing(instance, KERNEL_OBJECT_DARWIN_MEMORY, handle,
                                                                        alloc_size, &source_obj, &obj_id);
                host_memory_close(handle);
                if (err) {
                    if (kernel_object_valid(obj_id)) kernel_object_put(state->channels->objects, obj_id);
                    return err == -LINUX_EFAULT ? MACH_SEND_INVALID_DATA : DARWIN_KERN_NO_SPACE;
                }
                ool.address = moves->objects.count;
                moves->objects.ids[moves->objects.count++] = obj_id;
                moves->ool_created[moves->ool_count++] = obj_id;
            } else {
                ool.address = 0;
            }
            memcpy(at, &ool, sizeof(ool));
            offset += sizeof(ool);
            continue;
        }
        if (dtype == 2) { // MACH_MSG_OOL_PORTS_DESCRIPTOR
            if (offset + sizeof(DarwinMachOolDescriptor) > length) return MACH_SEND_INVALID_DATA;
            if (moves->objects.count >= MACH_CHANNEL_DESCRIPTORS) return MACH_SEND_INVALID_RIGHT;
            DarwinMachOolDescriptor ool;
            memcpy(&ool, at, sizeof(ool));
            uint8_t pdisp = ool.pad;
            const int p_make_so = pdisp == MACH_MAKE_SEND_ONCE;
            const int p_move_so = pdisp == MACH_MOVE_SEND_ONCE;
            const int p_so = p_make_so || p_move_so;
            if (!p_so && pdisp != MACH_COPY_SEND && pdisp != MACH_MOVE_SEND && pdisp != MACH_MAKE_SEND)
                return MACH_SEND_INVALID_RIGHT;
            if (ool.size) {
                if (!instance || ool.size > 4096) return MACH_SEND_INVALID_DATA;
                uint64_t byte_size = (uint64_t)ool.size * sizeof(uint32_t);
                const uint64_t page = memory->page_size;
                uint64_t alloc_size = (byte_size + page - 1) & ~(page - 1);
                int64_t handle;
                if (host_memory_create(alloc_size, &handle)) return DARWIN_KERN_NO_SPACE;
                uint32_t *view = host_memory_map(handle, alloc_size);
                int err = view ? host_memory_grow(handle, view, 0, alloc_size) : -LINUX_ENOMEM;
                if (!err && guest_copy_in(memory, ool.address, view, byte_size)) err = -LINUX_EFAULT;
                int port_err = 0;
                if (!err) {
                    for (uint32_t k = 0; k < ool.size; ++k) {
                        uint32_t pname = view[k];
                        if (!pname || pname == UINT32_MAX) continue;
                        DarwinPort *p = darwin_port(state, pname);
                        if (p && p->kind == DARWIN_PORT_DEAD && p->dead_refs &&
                            (pdisp == MACH_COPY_SEND || pdisp == MACH_MOVE_SEND || p_move_so)) {
                            view[k] = UINT32_MAX;
                            continue;
                        }
                        if (!p || (p->kind != DARWIN_PORT_RECEIVE && p->kind != DARWIN_PORT_REMOTE)) {
                            port_err = MACH_SEND_INVALID_RIGHT;
                            break;
                        }
                        if (p_make_so || pdisp == MACH_MAKE_SEND) {
                            if (p->kind != DARWIN_PORT_RECEIVE) { port_err = MACH_SEND_INVALID_RIGHT; break; }
                        } else if (p_move_so) {
                            if (!p->send_once_refs || moves->send_onces >= MACH_CHANNEL_DESCRIPTORS) {
                                port_err = MACH_SEND_INVALID_RIGHT;
                                break;
                            }
                            uint32_t used = 1 + (destination == p && destination_disposition == MACH_MOVE_SEND_ONCE);
                            for (uint32_t j = 0; j < moves->send_onces; ++j) used += moves->send_once[j] == p;
                            if (used > p->send_once_refs) { port_err = MACH_SEND_INVALID_RIGHT; break; }
                            moves->send_once[moves->send_onces++] = p;
                        } else {
                            if (!p->send_refs) { port_err = MACH_SEND_INVALID_RIGHT; break; }
                            if (pdisp == MACH_MOVE_SEND) {
                                if (moves->sends >= MACH_CHANNEL_DESCRIPTORS) { port_err = MACH_SEND_INVALID_RIGHT; break; }
                                uint32_t used = 1 + (destination == p && destination_disposition == MACH_MOVE_SEND);
                                for (uint32_t j = 0; j < moves->sends; ++j) used += moves->send[j] == p;
                                if (used > p->send_refs) { port_err = MACH_SEND_INVALID_RIGHT; break; }
                                moves->send[moves->sends++] = p;
                            }
                        }
                        port_err = darwin_mach_export(task, p);
                        if (port_err) break;
                        view[k] = p->channel;
                    }
                }
                if (view) host_memory_unmap(view, alloc_size);
                KernelObjectKey source_obj;
                KernelObjectId obj_id = {0};
                if (!err && !port_err)
                    err = kernel_instance_register_darwin_backing(instance, KERNEL_OBJECT_DARWIN_MEMORY, handle,
                                                                  alloc_size, &source_obj, &obj_id);
                host_memory_close(handle);
                if (port_err) return port_err;
                if (err) {
                    if (kernel_object_valid(obj_id)) kernel_object_put(state->channels->objects, obj_id);
                    return err == -LINUX_EFAULT ? MACH_SEND_INVALID_DATA : DARWIN_KERN_NO_SPACE;
                }
                ool.address = moves->objects.count;
                moves->objects.ids[moves->objects.count++] = obj_id;
                moves->ool_created[moves->ool_count++] = obj_id;
            } else {
                ool.address = 0;
            }
            ool.pad = p_so ? MACH_MOVE_SEND_ONCE : MACH_MOVE_SEND;
            memcpy(at, &ool, sizeof(ool));
            offset += sizeof(ool);
            continue;
        }
        if (dtype == 4) { // MACH_MSG_GUARDED_PORT_DESCRIPTOR
            if (offset + sizeof(DarwinMachGuardedPortDescriptor) > length) return MACH_SEND_INVALID_DATA;
            DarwinMachGuardedPortDescriptor guarded;
            memcpy(&guarded, at, sizeof(guarded));
            const int g_recv = guarded.disposition == MACH_MOVE_RECEIVE;
            const int g_make_so = guarded.disposition == MACH_MAKE_SEND_ONCE;
            const int g_move_so = guarded.disposition == MACH_MOVE_SEND_ONCE;
            const int g_so = g_make_so || g_move_so;
            if (!g_recv && !g_so && guarded.disposition != MACH_COPY_SEND &&
                guarded.disposition != MACH_MOVE_SEND && guarded.disposition != MACH_MAKE_SEND)
                return MACH_SEND_INVALID_RIGHT;
            if (guarded.name && guarded.name != UINT32_MAX) {
                DarwinPort *port = darwin_port(state, guarded.name);
                if (port && port->kind == DARWIN_PORT_DEAD && port->dead_refs &&
                    (guarded.disposition == MACH_COPY_SEND || guarded.disposition == MACH_MOVE_SEND || g_move_so)) {
                    guarded.name = UINT32_MAX;
                    guarded.disposition = g_so ? MACH_MOVE_SEND_ONCE : MACH_MOVE_SEND;
                    memcpy(at, &guarded, sizeof(guarded));
                    offset += sizeof(guarded);
                    continue;
                }
                if (!port || (port->kind != DARWIN_PORT_RECEIVE && port->kind != DARWIN_PORT_REMOTE))
                    return MACH_SEND_INVALID_RIGHT;
                if (g_recv) {
                    if (port->kind != DARWIN_PORT_RECEIVE || port == destination || port->receiver || port->timer)
                        return MACH_SEND_INVALID_RIGHT;
                    if (moves->receives >= MACH_CHANNEL_DESCRIPTORS) return MACH_SEND_INVALID_RIGHT;
                    for (uint32_t j = 0; j < moves->receives; ++j)
                        if (moves->receive[j] == port) return MACH_SEND_INVALID_RIGHT;
                    moves->receive[moves->receives++] = port;
                    guarded.context = port->queue_limit;
                    if (port->options & DARWIN_MPO_ENFORCE_REPLY_PORT) guarded.context |= MACH_CHANNEL_ENFORCE_REPLY;
                } else if (g_make_so || guarded.disposition == MACH_MAKE_SEND) {
                    if (port->kind != DARWIN_PORT_RECEIVE) return MACH_SEND_INVALID_RIGHT;
                } else if (g_move_so) {
                    if (!port->send_once_refs || moves->send_onces >= MACH_CHANNEL_DESCRIPTORS)
                        return MACH_SEND_INVALID_RIGHT;
                    uint32_t used = 1 + (destination == port && destination_disposition == MACH_MOVE_SEND_ONCE);
                    for (uint32_t j = 0; j < moves->send_onces; ++j) used += moves->send_once[j] == port;
                    if (used > port->send_once_refs) return MACH_SEND_INVALID_RIGHT;
                    moves->send_once[moves->send_onces++] = port;
                } else {
                    if (!port->send_refs) return MACH_SEND_INVALID_RIGHT;
                    if (guarded.disposition == MACH_MOVE_SEND) {
                        if (moves->sends >= MACH_CHANNEL_DESCRIPTORS) return MACH_SEND_INVALID_RIGHT;
                        uint32_t used = 1 + (destination == port && destination_disposition == MACH_MOVE_SEND);
                        for (uint32_t j = 0; j < moves->sends; ++j) used += moves->send[j] == port;
                        if (used > port->send_refs) return MACH_SEND_INVALID_RIGHT;
                        moves->send[moves->sends++] = port;
                    }
                }
                int result = darwin_mach_export(task, port);
                if (result) return result;
                guarded.name = port->channel;
                if (g_so && !moves->desc_reply_channel) moves->desc_reply_channel = port->channel;
            }
            guarded.disposition = g_recv ? MACH_MOVE_RECEIVE : g_so ? MACH_MOVE_SEND_ONCE : MACH_MOVE_SEND;
            memcpy(at, &guarded, sizeof(guarded));
            offset += sizeof(guarded);
            continue;
        }
        DarwinMachPortDescriptor descriptor;
        memcpy(&descriptor, at, sizeof(descriptor));
        offset += sizeof(descriptor);
        const int moving_receive = descriptor.disposition == MACH_MOVE_RECEIVE;
        const int making_send_once = descriptor.disposition == MACH_MAKE_SEND_ONCE;
        const int moving_send_once = descriptor.disposition == MACH_MOVE_SEND_ONCE;
        const int send_once = making_send_once || moving_send_once;
        if (descriptor.type || (!moving_receive && !send_once && descriptor.disposition != MACH_COPY_SEND &&
                                descriptor.disposition != MACH_MOVE_SEND && descriptor.disposition != MACH_MAKE_SEND))
            return MACH_SEND_INVALID_RIGHT;
        descriptor.pad = 0;
        if (!moving_receive && !send_once && ((descriptor.name == DARWIN_AUDIT_SESSION && state->audit_refs) ||
            (descriptor.name && descriptor.name != UINT32_MAX &&
             darwin_port(state, descriptor.name) &&
             darwin_port(state, descriptor.name)->kind == DARWIN_PORT_AUDIT_SESSION))) {
            int32_t target_asid = descriptor.name == DARWIN_AUDIT_SESSION
                ? darwin_audit_info(task).session : darwin_port(state, descriptor.name)->watch_pid;
            if (descriptor.name != DARWIN_AUDIT_SESSION) {
                DarwinPort *ap = darwin_port(state, descriptor.name);
                if (!ap->send_refs) return MACH_SEND_INVALID_RIGHT;
                if (descriptor.disposition == MACH_MOVE_SEND) {
                    if (moves->sends >= MACH_CHANNEL_DESCRIPTORS) return MACH_SEND_INVALID_RIGHT;
                    uint32_t used = 1 + (destination == ap && destination_disposition == MACH_MOVE_SEND);
                    for (uint32_t j = 0; j < moves->sends; ++j) used += moves->send[j] == ap;
                    if (used > ap->send_refs) return MACH_SEND_INVALID_RIGHT;
                    moves->send[moves->sends++] = ap;
                }
            }
            descriptor.type = MACH_CHANNEL_AUDIT_SESSION;
            descriptor.name = (uint32_t)target_asid;
            descriptor.disposition = MACH_MOVE_SEND;
            descriptor.reserved = 0;
            descriptor.pad = 0;
            memcpy(at, &descriptor, sizeof(descriptor));
            continue;
        }
        int32_t init_pid = (task->process->instance && task->process->instance->processes &&
                            task->process->instance->processes->records &&
                            task->process->instance->processes->records->darwin_init)
                           ? task->process->instance->processes->records->darwin_init : 1;
        int32_t recv_pid = (msg_id == 70000 && destination && destination->channel && state->channels)
                           ? kernel_channel_receiver_pid(state->channels, destination->channel) : 0;
        DarwinPort *task_port = darwin_port(state, descriptor.name);
        if (!moving_receive && !send_once &&
            ((descriptor.name == DARWIN_TASK_SELF &&
              !(msg_id == 70000 && (recv_pid == init_pid || recv_pid == task->process->pid))) ||
             (task_port && (task_port->kind == DARWIN_PORT_TASK_NAME || task_port->kind == DARWIN_PORT_TASK_ID_TOKEN)))) {
            int32_t target_pid = descriptor.name == DARWIN_TASK_SELF
                ? kernel_getpid(task) : task_port->watch_pid;
            if (descriptor.name != DARWIN_TASK_SELF) {
                DarwinPort *tp = darwin_port(state, descriptor.name);
                if (!tp->send_refs) return MACH_SEND_INVALID_RIGHT;
                if (descriptor.disposition == MACH_MOVE_SEND) {
                    if (moves->sends >= MACH_CHANNEL_DESCRIPTORS) return MACH_SEND_INVALID_RIGHT;
                    uint32_t used = 1 + (destination == tp && destination_disposition == MACH_MOVE_SEND);
                    for (uint32_t j = 0; j < moves->sends; ++j) used += moves->send[j] == tp;
                    if (used > tp->send_refs) return MACH_SEND_INVALID_RIGHT;
                    moves->send[moves->sends++] = tp;
                }
            }
            descriptor.type = descriptor.name == DARWIN_TASK_SELF ? MACH_CHANNEL_TASK_SELF :
                              task_port && task_port->kind == DARWIN_PORT_TASK_ID_TOKEN ?
                              MACH_CHANNEL_TASK_ID_TOKEN : MACH_CHANNEL_TASK_NAME;
            descriptor.name = (uint32_t)target_pid;
            descriptor.disposition = MACH_MOVE_SEND;
            descriptor.reserved = 0;
            descriptor.pad = 0;
            memcpy(at, &descriptor, sizeof(descriptor));
            continue;
        }
        if (!moving_receive && !send_once && descriptor.name && descriptor.name != UINT32_MAX &&
            darwin_port(state, descriptor.name) &&
            (darwin_port(state, descriptor.name)->kind == DARWIN_PORT_IOKIT ||
             (darwin_port(state, descriptor.name)->kind == DARWIN_PORT_SERVICE &&
              darwin_port(state, descriptor.name)->iokit_object))) {
            DarwinPort *ip = darwin_port(state, descriptor.name);
            if (!ip->send_refs) return MACH_SEND_INVALID_RIGHT;
            if (descriptor.disposition == MACH_MOVE_SEND) {
                if (moves->sends >= MACH_CHANNEL_DESCRIPTORS) return MACH_SEND_INVALID_RIGHT;
                uint32_t used = 1 + (destination == ip && destination_disposition == MACH_MOVE_SEND);
                for (uint32_t j = 0; j < moves->sends; ++j) used += moves->send[j] == ip;
                if (used > ip->send_refs) return MACH_SEND_INVALID_RIGHT;
                moves->send[moves->sends++] = ip;
            }
            descriptor.type = MACH_CHANNEL_IOKIT;
            descriptor.name = ip->iokit_object;
            descriptor.disposition = MACH_MOVE_SEND;
            descriptor.reserved = 0;
            descriptor.pad = 0;
            memcpy(at, &descriptor, sizeof(descriptor));
            continue;
        }
        if (descriptor.name && descriptor.name != UINT32_MAX) {
            DarwinPort *port = darwin_port(state, descriptor.name);
            if (port && port->kind == DARWIN_PORT_DEAD && port->dead_refs &&
                (descriptor.disposition == MACH_COPY_SEND || descriptor.disposition == MACH_MOVE_SEND || moving_send_once)) {
                descriptor.name = UINT32_MAX;
                descriptor.disposition = send_once ? MACH_MOVE_SEND_ONCE : MACH_MOVE_SEND;
                descriptor.reserved = 0;
                descriptor.pad = 0;
                memcpy(at, &descriptor, sizeof(descriptor));
                continue;
            }
            if (!port || (port->kind != DARWIN_PORT_RECEIVE && port->kind != DARWIN_PORT_REMOTE &&
                          !darwin_object_port(port))) return MACH_SEND_INVALID_RIGHT;
            if (moving_receive) {
                uint32_t type = port->options & DARWIN_MPO_PORT_TYPE;
                const int service = type == DARWIN_MPO_SERVICE_PORT;
                const int connection = type == DARWIN_MPO_CONNECTION_PORT ||
                                       type == DARWIN_MPO_CONNECTION_PORT_WITH_PORT_ARRAY;
                // Ordinary moves clear the old receiver's guard. The initial process may
                // hand off a service port once, after which the receive right is immovable.
                // Reply enforcement constrains replies, not transfer of the receive right.
                if (port->kind != DARWIN_PORT_RECEIVE || port == destination ||
                    (port->options & DARWIN_MPO_IMMOVABLE_RECEIVE) ||
                    (type && !connection && (!service || !darwin_manages_service_ports(task))) ||
                    port->receiver || port->timer) return MACH_SEND_INVALID_RIGHT;
                if (moves->receives >= MACH_CHANNEL_DESCRIPTORS) return MACH_SEND_INVALID_RIGHT;
                for (uint32_t j = 0; j < moves->receives; ++j)
                    if (moves->receive[j] == port) return MACH_SEND_INVALID_RIGHT;
                moves->receive[moves->receives++] = port;
                descriptor.pad = port->queue_limit;
                if (service) descriptor.pad |= MACH_CHANNEL_SERVICE_RECEIVE;
                if (port->options & DARWIN_MPO_ENFORCE_REPLY_PORT) descriptor.pad |= MACH_CHANNEL_ENFORCE_REPLY;
            } else if (making_send_once) {
                if (port->kind != DARWIN_PORT_RECEIVE) return MACH_SEND_INVALID_RIGHT;
            } else if (moving_send_once) {
                if (!port->send_once_refs || darwin_object_port(port) || moves->send_onces >= MACH_CHANNEL_DESCRIPTORS)
                    return MACH_SEND_INVALID_RIGHT;
                uint32_t used = 1 + (destination == port && destination_disposition == MACH_MOVE_SEND_ONCE);
                for (uint32_t j = 0; j < moves->send_onces; ++j) used += moves->send_once[j] == port;
                if (used > port->send_once_refs) return MACH_SEND_INVALID_RIGHT;
                moves->send_once[moves->send_onces++] = port;
            } else if (descriptor.disposition == MACH_MAKE_SEND) {
                if (port->kind != DARWIN_PORT_RECEIVE) return MACH_SEND_INVALID_RIGHT;
            } else if (!port->send_refs) return MACH_SEND_INVALID_RIGHT;
            if (descriptor.disposition == MACH_MOVE_SEND) {
                if (moves->sends >= MACH_CHANNEL_DESCRIPTORS) return MACH_SEND_INVALID_RIGHT;
                uint32_t used = 1 + (destination == port && destination_disposition == MACH_MOVE_SEND);
                for (uint32_t j = 0; j < moves->sends; ++j) used += moves->send[j] == port;
                if (used > port->send_refs) return MACH_SEND_INVALID_RIGHT;
                moves->send[moves->sends++] = port;
            }
            if (darwin_object_port(port)) {
                if (moves->objects.count >= MACH_CHANNEL_DESCRIPTORS) return MACH_SEND_INVALID_RIGHT;
                descriptor.type = MACH_CHANNEL_OBJECT;
                descriptor.name = moves->objects.count;
                moves->objects.ids[moves->objects.count++] = port->object;
            } else {
                int result = darwin_mach_export(task, port);
                if (result) return result;
                descriptor.name = port->channel;
                if (send_once && !moves->desc_reply_channel) moves->desc_reply_channel = port->channel;
            }
        }
        descriptor.disposition = moving_receive ? MACH_MOVE_RECEIVE :
            send_once ? MACH_MOVE_SEND_ONCE : MACH_MOVE_SEND;
        descriptor.reserved = 0;
        memcpy(at, &descriptor, sizeof(descriptor));
    }
    return DARWIN_KERN_SUCCESS;
}

typedef struct {
    DarwinMachEnvelope envelope;
    KernelChannelPart parts[2];
} DarwinMachQueuedMessage;

static int darwin_mach_prepare_prefix(KernelTask *task, const DarwinPort *port, DarwinMachQueuedMessage *queued,
                                      KernelChannelMessage *messages) {
    assert((queued && messages) || !port->messages); // the caller made room for the port's message_count
    for (const DarwinMachPacket *packet = port->messages; packet; packet = packet->next, ++queued, ++messages) {
        queued->envelope = (DarwinMachEnvelope){.header = packet->header};
        queued->envelope.header.remote_port = queued->envelope.header.local_port = 0;
        memcpy(queued->envelope.audit, packet->audit, sizeof(packet->audit));
        queued->envelope.backup_name = packet->backup_name;
        queued->envelope.backup_guard = packet->backup_guard;
        if (packet->header.remote_port) {
            DarwinPort *reply = darwin_port(&task->process->darwin, packet->header.remote_port);
            const unsigned rdisp = packet->header.bits & 255u;
            const int has_right = rdisp == MACH_MOVE_SEND_ONCE ? (reply && reply->send_once_refs)
                                : rdisp == MACH_MOVE_SEND ? (reply && reply->send_refs) : 0;
            if (!has_right) return MACH_SEND_INVALID_RIGHT;
            int error = darwin_mach_export(task, reply);
            if (error) return error;
            queued->envelope.reply_channel = reply->channel;
        }
        queued->parts[0] = (KernelChannelPart){&queued->envelope, sizeof(queued->envelope)};
        queued->parts[1] = (KernelChannelPart){packet->body, packet->header.size - sizeof(packet->header)};
        *messages = (KernelChannelMessage){.parts = queued->parts, .count = 2, .objects = &packet->objects};
    }
    return 0;
}

static int darwin_mach_send_moves(KernelTask *task, uint32_t carrier, KernelChannelMessage message,
                                   const DarwinMachMoves *moves) {
    DarwinAbiState *state = &task->process->darwin;
    size_t total = 0;
    for (uint32_t i = 0; i < moves->receives; ++i) total += moves->receive[i]->message_count;
    if (total >= KERNEL_CHANNEL_SLOTS) return MACH_SEND_TIMED_OUT;
    DarwinMachQueuedMessage *queued = total ? malloc(total * sizeof(*queued)) : NULL;
    KernelChannelMessage *prefix = total ? malloc(total * sizeof(*prefix)) : NULL;
    if (total && (!queued || !prefix)) {
        free(queued);
        free(prefix);
        return DARWIN_KERN_NO_SPACE;
    }
    KernelChannelMove transfers[MACH_CHANNEL_DESCRIPTORS];
    size_t offset = 0;
    for (uint32_t i = 0; i < moves->receives; ++i) {
        DarwinPort *port = moves->receive[i];
        int error = darwin_mach_prepare_prefix(task, port, queued + offset, prefix + offset);
        if (error) {
            free(queued);
            free(prefix);
            return error;
        }
        transfers[i] = (KernelChannelMove){.channel = port->channel, .prefix = prefix + offset,
                                           .count = port->message_count};
        offset += port->message_count;
    }
    int error = kernel_channel_send_moves(state->channels, carrier, message, transfers, moves->receives);
    free(queued);
    free(prefix);
    if (error == -LINUX_EAGAIN) return error;
    if (error == -LINUX_EINVAL || error == -LINUX_EPERM) return MACH_SEND_INVALID_RIGHT;
    return error ? DARWIN_MACH_SEND_INVALID_DEST : 0;
}

static void darwin_mach_finish_move(DarwinAbiState *state, const DarwinHost *darwin, DarwinPort *port) {
    // The shared carrier owns the receive right and queued packets. Drop only
    // the old private packet wrappers and task-local reply references.
    port->channel_owner = 0;
    while (port->messages) {
        darwin_mach_drop_reply(state, &port->messages->header, 0);
        darwin_mach_pop(state, darwin, port);
    }
    darwin_mach_clear(state, darwin, port);
    *port = (DarwinPort){.name = port->name, .slot = port->slot, .kind = DARWIN_PORT_REMOTE, .channel = port->channel,
                         .send_refs = port->send_refs, .send_once_refs = port->send_once_refs};
    if (port->send_refs && port->channel && state->channels) {
        port->counted_sender = 1;
        kernel_channel_sender_add(state->channels, port->channel);
    }
    darwin_mach_forget_unreferenced(state, port);
}

static int darwin_mach_send_channel(KernelTask *task, const DarwinHost *darwin,
                                    DarwinPort *port, DarwinMachHeader header, void *body, size_t length) {
    DarwinAbiState *state = &task->process->darwin;
    unsigned disposition = header.bits & 255;
    if (port->kind == DARWIN_PORT_DEAD) {
        if ((disposition == MACH_COPY_SEND || disposition == MACH_MOVE_SEND || disposition == MACH_MOVE_SEND_ONCE) &&
            port->dead_refs)
            return DARWIN_MACH_SEND_INVALID_DEST;
        return MACH_SEND_INVALID_RIGHT;
    }
    if (disposition == MACH_MAKE_SEND || disposition == MACH_MAKE_SEND_ONCE) {
        if (port->kind != DARWIN_PORT_RECEIVE) return MACH_SEND_INVALID_RIGHT;
    } else if (disposition == MACH_MOVE_SEND_ONCE ? !port->send_once_refs :
        (!port->send_refs || (disposition != MACH_COPY_SEND && disposition != MACH_MOVE_SEND)))
        return MACH_SEND_INVALID_RIGHT;
    if (port->kind == DARWIN_PORT_RECEIVE) {
        int error = darwin_mach_export(task, port);
        if (error) return error;
    }
    if (!state->channels || !port->channel) return DARWIN_MACH_SEND_INVALID_DEST;
    if (!kernel_darwin_voucher_valid(state, header.voucher)) return MACH_SEND_INVALID_DATA;

    const uint32_t complex = header.bits & 0x80000000u;
    DarwinMachEnvelope envelope = {.header = {.bits = complex | (((disposition == MACH_MOVE_SEND_ONCE ||
        disposition == MACH_MAKE_SEND_ONCE) ? MACH_MOVE_SEND_ONCE : MACH_MOVE_SEND) << 8),
        .size = header.size, .id = header.id}};
    DarwinMachMoves moves = {0};
    if (header.local_port) {
        unsigned reply_disp = (header.bits >> 8) & 255;
        if (reply_disp == MACH_MAKE_SEND_ONCE || reply_disp == MACH_MAKE_SEND) {
            DarwinPort *reply = kernel_darwin_receive_port(state, header.local_port);
            if (!reply) return MACH_SEND_INVALID_RIGHT;
            int error = darwin_mach_export(task, reply);
            if (error) return error;
            envelope.reply_channel = reply->channel;
            envelope.header.bits |= (reply_disp == MACH_MAKE_SEND_ONCE ? MACH_MOVE_SEND_ONCE : MACH_MOVE_SEND);
        } else if (reply_disp == MACH_COPY_SEND || reply_disp == MACH_MOVE_SEND) {
            if (header.local_port != UINT32_MAX) {
                DarwinPort *reply = darwin_port(state, header.local_port);
                if (reply && reply->kind == DARWIN_PORT_DEAD && reply->dead_refs) {
                    // XNU marshals a dead reply port in msgh_local_port without failing the send.
                } else {
                    uint32_t needed = (reply_disp == MACH_MOVE_SEND) ? (1u + (reply == port && disposition == MACH_MOVE_SEND)) : 1u;
                    if (!reply || reply->send_refs < needed) return MACH_SEND_INVALID_RIGHT;
                    if (reply_disp == MACH_MOVE_SEND && moves.sends >= MACH_CHANNEL_DESCRIPTORS) return MACH_SEND_INVALID_RIGHT;
                    int error = darwin_mach_export(task, reply);
                    if (error) return error;
                    envelope.reply_channel = reply->channel;
                    envelope.header.bits |= MACH_MOVE_SEND;
                    if (reply_disp == MACH_MOVE_SEND) moves.send[moves.sends++] = reply;
                }
            }
        } else {
            return MACH_SEND_INVALID_RIGHT;
        }
    }
    int parsed = complex ? darwin_mach_copyin_channel(task, port, disposition, header.id, body, length, &moves) : 0;
    if (parsed) {
        for (uint32_t i = 0; i < moves.ool_count; ++i)
            kernel_object_put(state->channels->objects, moves.ool_created[i]);
        return parsed;
    }
    darwin_audit_token(task, envelope.audit);
    const KernelChannelPart parts[] = {{&envelope, sizeof(envelope)}, {body, length}};
    const size_t part_count = length ? 2 : 1;
    const uint32_t send_once_reply = envelope.reply_channel ? envelope.reply_channel : moves.desc_reply_channel;
    int result;
    if (moves.receives || moves.objects.count) {
        const KernelChannelMessage message = {.parts = parts, .count = part_count, .objects = &moves.objects,
                                              .reply_channel = send_once_reply};
        result = darwin_mach_send_moves(task, port->channel, message, &moves);
    } else {
        int error = disposition == MACH_MOVE_SEND_ONCE
            ? kernel_channel_try_send_urgent(state->channels, port->channel, parts, part_count, send_once_reply)
            : kernel_channel_try_send_reply(state->channels, port->channel, parts, part_count, send_once_reply);
        result = error == -LINUX_EAGAIN ? error : error ? DARWIN_MACH_SEND_INVALID_DEST : 0;
    }
    for (uint32_t i = 0; i < moves.ool_count; ++i)
        kernel_object_put(state->channels->objects, moves.ool_created[i]);
    if (result) {
        if (result == DARWIN_MACH_SEND_INVALID_DEST && (port->dead_name_notify || port->send_possible_notify) &&
            kernel_channel_is_dead(state->channels, port->channel))
            darwin_deliver_dead_name(task, darwin, port);
        return result;
    }
    for (uint32_t i = 0; i < moves.sends; ++i) --moves.send[i]->send_refs;
    for (uint32_t i = 0; i < moves.send_onces; ++i) --moves.send_once[i]->send_once_refs;
    if (disposition == MACH_MOVE_SEND) --port->send_refs;
    if (disposition == MACH_MOVE_SEND_ONCE) --port->send_once_refs;
    for (uint32_t i = 0; i < moves.sends; ++i) {
        DarwinPort *moved = moves.send[i];
        if (darwin_object_port(moved) && !moved->send_refs) darwin_object_port_drop(state, moved);
        else darwin_mach_forget_unreferenced(state, moved);
    }
    for (uint32_t i = 0; i < moves.send_onces; ++i) darwin_mach_forget_unreferenced(state, moves.send_once[i]);
    for (uint32_t i = 0; i < moves.receives; ++i) {
        darwin_mach_finish_move(state, darwin, moves.receive[i]);
        state->mach_poll_dirty = 1;
    }
    if (port->kind == DARWIN_PORT_RECEIVE) kernel_darwin_poll_mach(task, darwin);
    darwin_mach_forget_unreferenced(state, port);
    // Both queue_message and kernel_channel_send_moves already ring the receiving
    // holders after publishing the packet. Do not wake every worker's service relay.
    return DARWIN_KERN_SUCCESS;
}

static int darwin_mach_send_wait(KernelTask *task, const DarwinHost *darwin,
                                 DarwinPort *port, uint64_t address, DarwinMachHeader header,
                                 uint32_t options, uint32_t timeout) {
    if (header.size < sizeof(header) || header.size > MACH_MESSAGE_MAX) return MACH_SEND_INVALID_DATA;
    size_t length = header.size - sizeof(header);
    int complex = length && (header.bits & 0x80000000u);
    // Copy the user message once. A complex body needs scratch space to translate its descriptors.
    unsigned char *original = length ? malloc(complex ? 2 * length : length) : NULL;
    if (length && !original) return DARWIN_KERN_NO_SPACE;
    if (length && guest_copy_in(task->process->memory, address + sizeof(header), original, length)) {
        free(original);
        return MACH_SEND_INVALID_DATA;
    }
    void *body = complex ? memcpy(original + length, original, length) : original;
    int result = darwin_mach_send_channel(task, darwin, port, header, body, length);
    if (result != -LINUX_EAGAIN) goto out;
    Instance *instance = task->process->instance;
    if (!instance || !instance->events || !instance->wake || !darwin->unlock_before_wait || !darwin->lock_after_wait)
        goto out;

    // XNU semantics: MACH_SEND_TIMEOUT with timeout=0 returns MACH_SEND_TIMED_OUT
    // immediately on full queues (e.g. non-blocking os_log) instead of stalling callers;
    // when MACH_SEND_NOTIFY (0x80) is set, arm MACH_NOTIFY_SEND_POSSIBLE on the port.
    if ((options & MACH_SEND_TIMEOUT) && !timeout) {
        if ((options & 0x80u) && port->send_possible_notify) {
            port->send_possible_armed = 1;
            darwin_watch_writable(task, &task->process->darwin, 1);
            ++task->process->darwin.notify_watch_count;
            task->process->darwin.mach_poll_dirty = 1;
            darwin_sync_channel_notify_arm(task, &task->process->darwin);
        }
        goto out;
    }
    const int64_t deadline = options & MACH_SEND_TIMEOUT ? kernel_clock_monotonic_ns() + (int64_t)timeout * 1000000 : -1;
    KernelThreadBlocker blocker;
    kernel_blocker_init(&blocker);
    KernelWaiter waiter = {.blocker = &blocker, .interest_mask = GUEST_EVENT_OUT};
    KernelWakePoint *space = &instance->events->channel_space;
    KernelWakeWatch watch;
    kernel_wake_watch_call(instance->wake, &watch, space);
    kernel_wq_add(&watch.queue, &waiter);
    for (;;) {
        kernel_blocker_reset(&blocker);
        kernel_wake_arm(instance->wake, space);
        // Another thread may have moved or dropped the destination while this sender slept.
        port = darwin_port(&task->process->darwin, header.remote_port);
        if (!port || (port->kind != DARWIN_PORT_RECEIVE && port->kind != DARWIN_PORT_REMOTE)) {
            result = DARWIN_MACH_SEND_INVALID_DEST;
            break;
        }
        if (complex) memcpy(body, original, length);
        result = darwin_mach_send_channel(task, darwin, port, header, body, length);
        if (result != -LINUX_EAGAIN) break;
        if (deadline >= 0 && kernel_clock_monotonic_ns() >= deadline) break;
        kernel_darwin_wait_unlock(kernel_current, darwin);
        int woke = kernel_blocker_wait_interruptible(&blocker, deadline);
        kernel_darwin_wait_lock(kernel_current, darwin);
        if (woke) {
            result = woke == -LINUX_ETIMEDOUT ? MACH_SEND_TIMED_OUT : MACH_SEND_INTERRUPTED;
            break;
        }
    }
    kernel_wq_remove(&watch.queue, &waiter);
    kernel_wake_unwatch_and_disarm(instance->wake, &watch);
    kernel_blocker_destroy(&blocker);
out:
    free(original);
    return result == -LINUX_EAGAIN ? MACH_SEND_TIMED_OUT : result;
}

int kernel_darwin_ingest_mach(KernelTask *task, const DarwinHost *darwin,
                              uint32_t name, uintptr_t receiver, const void *raw, uint32_t capacity) {
    DarwinPort *port = kernel_darwin_receive_port(&task->process->darwin, name);
    if (!port || port->receiver != receiver || port->message_count >= port->queue_limit) return 0;
    DarwinMachHeader header;
    if (capacity < sizeof(header)) return 0;
    memcpy(&header, raw, sizeof(header));
    if (header.remote_port || header.voucher || header.size < sizeof(header) || header.size > capacity ||
        header.size > MACH_MESSAGE_MAX) return 0;
    header.local_port = name;
    size_t length = header.size - sizeof(header);
    size_t padded = (length + 3) & ~(size_t)3;
    const unsigned char *bytes = raw;
    size_t trailer = sizeof(header) + padded;
    uint32_t trailer_size;
    if (trailer + 8 > capacity) return 0;
    memcpy(&trailer_size, bytes + trailer + 4, sizeof(trailer_size));
    if (trailer_size < 8 || trailer_size > 128 || trailer + trailer_size > capacity) return 0;
    if (header.bits & 0x80000000u) {
        DarwinMachPacket *packet = calloc(1, sizeof(*packet));
        if (!packet) return 0;
        packet->forwarded = malloc(trailer + trailer_size);
        if (!packet->forwarded) { free(packet); return 0; }
        memcpy(packet->forwarded, raw, trailer + trailer_size);
        packet->header = header;
        darwin_mach_enqueue(task, darwin, port, packet);
        return 1;
    }
    DarwinMachPacket *packet = calloc(1, sizeof(*packet) + padded);
    if (!packet) return 0;
    packet->header = header;
    memcpy(packet->body, bytes + sizeof(header), length);
    if (trailer_size >= 52) memcpy(packet->audit, bytes + trailer + 20, sizeof(packet->audit));
    darwin_mach_enqueue(task, darwin, port, packet);
    return 0;
}

static int darwin_mach_send_local(KernelTask *task, const DarwinHost *darwin,
                                  DarwinPort *port, uint64_t address, DarwinMachHeader header,
                                  uint32_t options, uint32_t timeout) {
    unsigned disposition = header.bits & 255;
    if (port->kind == DARWIN_PORT_DEAD) {
        if ((disposition == MACH_COPY_SEND || disposition == MACH_MOVE_SEND || disposition == MACH_MOVE_SEND_ONCE) &&
            port->dead_refs)
            return DARWIN_MACH_SEND_INVALID_DEST;
        return MACH_SEND_INVALID_RIGHT;
    }
    if (disposition == MACH_MAKE_SEND || disposition == MACH_MAKE_SEND_ONCE) {
        if (port->kind != DARWIN_PORT_RECEIVE) return MACH_SEND_INVALID_RIGHT;
    } else if (disposition == MACH_MOVE_SEND_ONCE ? !port->send_once_refs :
        (!port->send_refs || (disposition != MACH_COPY_SEND && disposition != MACH_MOVE_SEND)))
        return MACH_SEND_INVALID_RIGHT;
    DarwinAbiState *state = &task->process->darwin;
    if ((header.bits & 0x80000000u) || !kernel_darwin_voucher_valid(state, header.voucher) ||
        header.size < sizeof(header) || header.size > MACH_MESSAGE_MAX) return MACH_SEND_INVALID_DATA;

    // XNU ipc_mqueue_send semantics: send-once rights and MACH_SEND_ALWAYS bypass qlimit.
    int bypass_qlimit = (disposition == MACH_MOVE_SEND_ONCE || disposition == MACH_MAKE_SEND_ONCE ||
                         (options & 0x10000u /* MACH_SEND_ALWAYS */));
    if (!bypass_qlimit && port->message_count >= port->queue_limit) {
        if ((options & MACH_SEND_TIMEOUT) && !timeout) {
            if ((options & 0x80u /* MACH_SEND_NOTIFY */) && port->send_possible_notify) {
                port->send_possible_armed = 1;
                darwin_watch_writable(task, state, 1);
                ++state->notify_watch_count;
                state->mach_poll_dirty = 1;
                darwin_sync_channel_notify_arm(task, state);
            }
            return MACH_SEND_TIMED_OUT;
        }
        if (!darwin || !darwin->unlock_before_wait || !darwin->lock_after_wait) return MACH_SEND_TIMED_OUT;
        const int64_t deadline = (options & MACH_SEND_TIMEOUT)
                                     ? kernel_clock_monotonic_ns() + (int64_t)timeout * 1000000
                                     : -1;
        DarwinMachWait wait = {0};
        kernel_blocker_init(&wait.blocker);
        int wait_err = 0;
        for (;;) {
            if (__atomic_load_n(&task->exiting, __ATOMIC_ACQUIRE)) {
                wait_err = MACH_SEND_INTERRUPTED;
                break;
            }
            port = kernel_darwin_receive_port(state, header.remote_port);
            if (!port) { wait_err = DARWIN_MACH_SEND_INVALID_DEST; break; }
            if (port->message_count < port->queue_limit) break;
            if (deadline >= 0 && kernel_clock_monotonic_ns() >= deadline) {
                wait_err = MACH_SEND_TIMED_OUT;
                break;
            }
            wait.result = 0;
            wait.next = port->senders;
            port->senders = &wait;
            kernel_darwin_wait_unlock(kernel_current, darwin);
            int woke = kernel_blocker_wait_interruptible(&wait.blocker, deadline);
            kernel_darwin_wait_lock(kernel_current, darwin);
            DarwinPort *still = kernel_darwin_receive_port(state, header.remote_port);
            if (still) {
                DarwinMachWait **link = &still->senders;
                while (*link && *link != &wait) link = &(*link)->next;
                if (*link == &wait) *link = wait.next;
            }
            if (wait.result) { wait_err = wait.result; break; }
            if (woke) {
                wait_err = woke == -LINUX_ETIMEDOUT ? MACH_SEND_TIMED_OUT : MACH_SEND_INTERRUPTED;
                break;
            }
        }
        kernel_blocker_destroy(&wait.blocker);
        if (wait_err) return wait_err;
        if (disposition == MACH_MAKE_SEND || disposition == MACH_MAKE_SEND_ONCE) {
            if (port->kind != DARWIN_PORT_RECEIVE) return MACH_SEND_INVALID_RIGHT;
        } else if (disposition == MACH_MOVE_SEND_ONCE ? !port->send_once_refs :
            (!port->send_refs || (disposition != MACH_COPY_SEND && disposition != MACH_MOVE_SEND)))
            return MACH_SEND_INVALID_RIGHT;
    }

    unsigned reply_disposition = (header.bits >> 8) & 255;
    DarwinPort *reply = NULL;
    unsigned local_out_disp = 0;
    if (header.local_port) {
        if (reply_disposition == MACH_MAKE_SEND_ONCE) {
            reply = kernel_darwin_receive_port(state, header.local_port);
            if (!reply || reply->send_once_refs == UINT16_MAX) return MACH_SEND_INVALID_RIGHT;
            local_out_disp = MACH_MOVE_SEND_ONCE;
        } else if (reply_disposition == MACH_MAKE_SEND) {
            reply = kernel_darwin_receive_port(state, header.local_port);
            if (!reply || reply->send_refs == UINT16_MAX) return MACH_SEND_INVALID_RIGHT;
            local_out_disp = MACH_MOVE_SEND;
        } else if (reply_disposition == MACH_COPY_SEND || reply_disposition == MACH_MOVE_SEND) {
            reply = darwin_port(state, header.local_port);
            if (!reply || !reply->send_refs || (reply_disposition == MACH_COPY_SEND && reply->send_refs == UINT16_MAX))
                return MACH_SEND_INVALID_RIGHT;
            local_out_disp = MACH_MOVE_SEND;
        } else {
            return MACH_SEND_INVALID_RIGHT;
        }
    }
    size_t length = header.size - sizeof(header);
    size_t padded = (length + 3) & ~(size_t)3;
    DarwinMachPacket *packet = calloc(1, sizeof(*packet) + padded);
    if (!packet) return DARWIN_KERN_NO_SPACE;
    if (guest_copy_in(task->process->memory, address + sizeof(header), packet->body, length)) {
        free(packet);
        return MACH_SEND_INVALID_DATA;
    }
    unsigned recv_disp = (disposition == MACH_MOVE_SEND_ONCE || disposition == MACH_MAKE_SEND_ONCE)
                             ? MACH_MOVE_SEND_ONCE : MACH_MOVE_SEND;
    packet->header = (DarwinMachHeader){.bits = recv_disp << 8, .size = header.size,
                                        .local_port = port->name, .id = header.id};
    if (disposition == MACH_COPY_SEND) packet->header.bits = MACH_MOVE_SEND << 8;
    if (reply) {
        if (local_out_disp == MACH_MOVE_SEND_ONCE) ++reply->send_once_refs;
        else if (reply_disposition != MACH_MOVE_SEND) ++reply->send_refs;
        packet->header.remote_port = reply->name;
        packet->header.bits |= local_out_disp;
    }
    darwin_audit_token(task, packet->audit);
    if (disposition == MACH_MOVE_SEND) --port->send_refs;
    if (disposition == MACH_MOVE_SEND_ONCE) --port->send_once_refs;
    darwin_mach_enqueue(task, darwin, port, packet);
    return DARWIN_KERN_SUCCESS;
}

enum { DARWIN_TIMER_IDLE = 1, DARWIN_TIMER_ARMED };

static void darwin_timer_check(KernelTask *task, const DarwinHost *darwin,
                               DarwinPort *port, int64_t now, int64_t *deadline) {
    if (port->timer != DARWIN_TIMER_ARMED) return;
    if (port->timer_deadline > now) {
        if (*deadline < 0 || port->timer_deadline < *deadline) *deadline = port->timer_deadline;
        return;
    }
    port->timer = DARWIN_TIMER_IDLE;
    if (port->messages) return;
    enum { TIMER_MESSAGE_BODY = 3 * sizeof(uint64_t) };
    DarwinMachPacket *packet = calloc(1, sizeof(*packet) + TIMER_MESSAGE_BODY);
    if (!packet) return;
    packet->header = (DarwinMachHeader){.bits = MACH_MOVE_SEND << 8,
                                        .size = sizeof(DarwinMachHeader) + TIMER_MESSAGE_BODY,
                                        .local_port = port->name};
    packet->audit[0] = UINT32_MAX;
    darwin_mach_enqueue(task, darwin, port, packet);
}

static int64_t darwin_timer_trap(KernelTask *task, const DarwinHost *darwin,
                                  int64_t number, const uint64_t args[8]) {
    DarwinAbiState *state = &task->process->darwin;
    if (number == -91) {
        uint32_t name = darwin_receive_port(state, 0, 1, 0);
        DarwinPort *port = kernel_darwin_receive_port(state, name);
        if (port) port->timer = DARWIN_TIMER_IDLE;
        return name;
    }
    DarwinPort *port = darwin_port(state, (uint32_t)args[0]);
    if (!port) return DARWIN_KERN_INVALID_NAME;
    if (port->kind != DARWIN_PORT_RECEIVE) return DARWIN_KERN_INVALID_RIGHT;
    if (!port->timer) return DARWIN_KERN_INVALID_ARGUMENT;
    if (number == -92) {
        darwin_mach_clear(state, darwin, port);
        *port = (DarwinPort){0};
        return DARWIN_KERN_SUCCESS;
    }
    int64_t now = kernel_clock_monotonic_ns(), deadline = -1;
    darwin_timer_check(task, darwin, port, now, &deadline);
    if (number == -94) {
        uint64_t expiration = port->timer == DARWIN_TIMER_ARMED ? port->timer_expiration : 0;
        port->timer = DARWIN_TIMER_IDLE;
        return args[1] && guest_copy_out(task->process->memory, args[1], &expiration, sizeof(expiration)) ?
               DARWIN_KERN_FAILURE : DARWIN_KERN_SUCCESS;
    }
    uint32_t timebase[2];
    if (number == -95 && args[1] > 1) return DARWIN_KERN_INVALID_ARGUMENT;
    if (!darwin->absolute_ticks || !darwin->timebase || darwin->timebase(timebase) || !timebase[1])
        return DARWIN_KERN_NOT_SUPPORTED;
    // The guest's tick counter and the core's monotonic clock can have different epochs.
    uint64_t expiration = args[number == -95 ? 2 : 1];
    uint64_t ticks = darwin->absolute_ticks();
    int64_t arm_time = kernel_clock_monotonic_ns();
    uint64_t remaining = expiration > ticks ? expiration - ticks : 0;
    __int128 ns = (__int128)remaining * timebase[0] / timebase[1] + arm_time;
    port->timer_expiration = expiration;
    port->timer_deadline = ns > INT64_MAX ? INT64_MAX : (int64_t)ns;
    port->timer = DARWIN_TIMER_ARMED;
    darwin_mach_signal_receivers(state, port);
    return DARWIN_KERN_SUCCESS;
}

static DarwinPort *darwin_mach_ready_port(DarwinAbiState *state, DarwinPort *port) {
    if (port->kind == DARWIN_PORT_RECEIVE) return port->messages ? port : NULL;
    if (!port->members || !state->port_slots) return NULL;
    size_t total_words = (state->port_slots + 63) / 64;
    if (total_words > DARWIN_PORT_WORDS) total_words = DARWIN_PORT_WORDS;
    size_t start_slot = port->sequence % state->port_slots;
    size_t start_word = start_slot / 64;
    size_t start_bit = start_slot % 64;
    for (size_t pass = 0; pass <= total_words; ++pass) {
        size_t word = (start_word + pass) % total_words;
        uint64_t members = port->members[word];
        if (pass == 0 && start_bit) members &= ~((UINT64_C(1) << start_bit) - 1);
        else if (pass == total_words) {
            if (!start_bit) break;
            members &= (UINT64_C(1) << start_bit) - 1;
        }
        for (; members; members &= members - 1) {
            size_t slot = 64 * word + (size_t)__builtin_ctzll(members);
            if (slot >= state->port_slots) break;
            DarwinPort *member = darwin_port_at(state, slot);
            if (member->messages) {
                port->sequence = (uint32_t)((slot + 1) % state->port_slots);
                return member;
            }
        }
    }
    return NULL;
}

static int64_t darwin_mach_check_timers(KernelTask *task, const DarwinHost *darwin,
                                        DarwinPort *port, int64_t deadline) {
    int64_t now = kernel_clock_monotonic_ns();
    if (port->kind == DARWIN_PORT_RECEIVE) {
        darwin_timer_check(task, darwin, port, now, &deadline);
    } else if (port->members) {
        DarwinAbiState *state = &task->process->darwin;
        for (size_t word = 0; word < DARWIN_PORT_WORDS; ++word)
            for (uint64_t members = port->members[word]; members; members &= members - 1)
                darwin_timer_check(task, darwin, darwin_port_at(state, 64 * word + __builtin_ctzll(members)),
                                   now, &deadline);
    }
    return deadline;
}

static void darwin_process_remote_maps(KernelTask *task, const DarwinHost *darwin);

// The ABI lock protects the receiver list and local delivery. Publish the
// interrupt callback before dropping it, and leave the task's sleeping slot
// before clearing the callback. A sender can win before the host wait starts.
// Distinguish returning from the host wait from resuming under the ABI
// lock. Keep the original wait identity and never dereference a port
// while unlocked. The existing sched.unblock marks entry to the ABI lock.
static void darwin_mach_relock(KernelTask *task, const DarwinHost *darwin, uint32_t channel, int direct) {
    if (task->record.log) record_ipc(task, REC_MACH_WAKE, channel, 0, 0, 0, 0, direct, 0, 0);
    kernel_darwin_wait_lock(task, darwin);
    if (task->record.log) record_ipc(task, REC_MACH_LOCKED, channel, 0, 0, 0, 0, direct, 0, 0);
}

static int darwin_mach_wait_channel(KernelTask *task, const DarwinHost *darwin, KernelThreadBlocker *blocker,
                                    KernelChannelWait *direct, int64_t deadline) {
    blocker->wake_cb = kernel_wake_channel_interrupt;
    blocker->wake_ctx = direct;
    kernel_blocker_enter_interruptible(blocker);
    // An arrival before arming went to the relay. Recheck the shared queue
    // while the private port queue is still protected by the ABI lock.
    int ready = kernel_channel_ready(task->process->darwin.channels, direct->channel);
    kernel_darwin_wait_unlock(kernel_current, darwin);
    if (!ready && !kernel_signal_deliverable(task)) {
        // Bound the race with a host signal delivered just before sleeping.
        // A long or interrupted receive resumes on the ordinary blocker.
        int64_t limit = kernel_clock_monotonic_ns() + 100000000;
        kernel_wake_channel_wait(direct, deadline < 0 || deadline > limit ? limit : deadline);
    }
    int interrupted = kernel_signal_deliverable(task) != 0;
    kernel_blocker_leave_interruptible();
    darwin_mach_relock(kernel_current, darwin, direct->channel, 1);
    kernel_wake_channel_disarm(direct);
    blocker->wake_cb = NULL;
    blocker->wake_ctx = NULL;
    if (interrupted) return -LINUX_EINTR;
    return deadline >= 0 && kernel_clock_monotonic_ns() >= deadline ? -LINUX_ETIMEDOUT : 0;
}

static int darwin_mach_receive_wait(KernelTask *task, const DarwinHost *darwin,
                                    uint32_t name, uint64_t address,
                                    uint32_t capacity, uint32_t options, uint32_t timeout) {
    DarwinAbiState *state = &task->process->darwin;
    DarwinPort *port = darwin_port(state, name);
    if (!port || (port->kind != DARWIN_PORT_RECEIVE && port->kind != DARWIN_PORT_SET)) return MACH_RECEIVE_INVALID_NAME;
    if (port->sets) return MACH_RECEIVE_IN_SET;
    uint32_t size = 0;
    int64_t deadline = -1;
    if (options & MACH_RECEIVE_TIMEOUT) deadline = kernel_clock_monotonic_ns() + (int64_t)timeout * 1000000;
    int64_t wake_at = darwin_mach_check_timers(task, darwin, port, deadline);
    kernel_darwin_poll_mach(task, darwin);
    DarwinPort *ready = darwin_mach_ready_port(state, port);
    if (ready) return kernel_darwin_receive_message(task, darwin, ready, address, capacity, options, &size);
    if ((options & MACH_RECEIVE_TIMEOUT) && !timeout) return MACH_RECEIVE_TIMED_OUT;
    if (!darwin->unlock_before_wait || !darwin->lock_after_wait) return DARWIN_KERN_NOT_SUPPORTED;
    uint32_t port_name = port->name;
    if (task->record.log)
        record_ipc(task, REC_MACH_WAIT, port->channel, 0, 0, 0, 0, port_name, 0, 0);
    DarwinMachWait wait = {.next = port->receivers};
    kernel_blocker_init(&wait.blocker);
    port->receivers = &wait;
    Instance *instance = task->process->instance;
    // Only the first waiter on a single exported receive right can take
    // over the relay's poll. Other threads and port sets keep using it.
    int try_direct = !wait.next && port->kind == DARWIN_PORT_RECEIVE && state->channels &&
                     port->channel_owner == task->process->pid && instance && instance->wake &&
                     instance->wake->pid == task->process->pid;
    int result;
    for (;;) {
        darwin_process_remote_maps(task, darwin);
        kernel_blocker_reset(&wait.blocker);
        int64_t sleep_at = wake_at;
        if (atomic_load_explicit(&task->process->freezing, memory_order_acquire) ||
            __atomic_load_n(&task->exiting, __ATOMIC_ACQUIRE)) {
            result = -LINUX_ERESTARTNOINTR;
            break;
        }
        KernelChannelWait direct;
        int woke;
        int armed = try_direct && kernel_wake_channel_arm(instance->wake, port->channel, &direct);
        if (armed) {
            woke = darwin_mach_wait_channel(task, darwin, &wait.blocker, &direct, sleep_at);
        } else {
            uint32_t channel = port->channel;
            kernel_darwin_wait_unlock(kernel_current, darwin);
            woke = (options & MACH_RECEIVE_INTERRUPT)
                       ? kernel_blocker_wait_interruptible(&wait.blocker, sleep_at)
                       : kernel_blocker_wait_control(&wait.blocker, sleep_at);
            darwin_mach_relock(kernel_current, darwin, channel, 0);
        }
        try_direct = 0;
        if (__atomic_load_n(&task->exiting, __ATOMIC_ACQUIRE)) {
            if (armed) kernel_wake_ring_self(instance->wake);
            result = -LINUX_ERESTARTNOINTR;
            break;
        }
        darwin_process_remote_maps(task, darwin);
        if (wait.result) { result = wait.result; break; }
        kernel_darwin_poll_mach(task, darwin);
        // poll_mach may drop/reacquire abi_lock via workqueue spawn_worker; re-check port liveness.
        if (wait.result) { result = wait.result; break; }
        if (darwin_port(state, port_name) != port) { result = MACH_RECEIVE_PORT_DIED; break; }
        wake_at = darwin_mach_check_timers(task, darwin, port, deadline);
        ready = darwin_mach_ready_port(state, port);
        if (ready) {
            result = kernel_darwin_receive_message(task, darwin, ready, address, capacity, options, &size);
            break;
        }
        if (atomic_load_explicit(&task->process->freezing, memory_order_acquire)) {
            result = -LINUX_ERESTARTNOINTR;
            break;
        }
        if (woke == -LINUX_ETIMEDOUT && deadline >= 0 && kernel_clock_monotonic_ns() >= deadline) {
            result = MACH_RECEIVE_TIMED_OUT;
            break;
        }
        if (woke && woke != -LINUX_ETIMEDOUT) {
            if (options & MACH_RECEIVE_INTERRUPT) { result = MACH_RECEIVE_INTERRUPTED; break; }
        }
    }
    if (wait.result != MACH_RECEIVE_PORT_DIED) {
        DarwinMachWait **entry = &port->receivers;
        while (*entry != &wait) entry = &(*entry)->next;
        *entry = wait.next;
        if (port->receivers && darwin_mach_ready_port(state, port)) kernel_blocker_signal(&port->receivers->blocker, 0);
    }
    kernel_blocker_destroy(&wait.blocker);
    return result;
}

uint32_t kernel_darwin_thread_port(DarwinAbiState *state) {
    uint32_t name = darwin_receive_port(state, 0, 0, 0);
    DarwinPort *port = darwin_port(state, name);
    if (port) {
        port->kind = DARWIN_PORT_THREAD;
        port->send_refs = 1;
    }
    return name;
}

void kernel_darwin_discard_thread_port(DarwinAbiState *state, uint32_t name) {
    DarwinPort *port = darwin_port(state, name);
    if (!port || port->kind != DARWIN_PORT_THREAD) return;
    // The thread owns one reference. Outstanding copies in task_threads
    // replies remain deallocatable after the thread has terminated.
    uint32_t copies = port->send_refs ? port->send_refs - 1 : 0;
    if (copies) *port = (DarwinPort){.name = name, .slot = port->slot, .kind = DARWIN_PORT_DEAD, .dead_refs = copies};
    else *port = (DarwinPort){0};
}

int kernel_darwin_voucher_valid(DarwinAbiState *state, uint32_t name) {
    const DarwinPort *port = darwin_port(state, name);
    return !name || (port && port->kind == DARWIN_PORT_VOUCHER && port->send_refs);
}

typedef struct DarwinSemaphoreWait {
    struct DarwinSemaphoreWait *next;
    KernelThreadBlocker blocker;
    int result;
} DarwinSemaphoreWait;

static void darwin_semaphore_finish(DarwinPort *port, int result) {
    DarwinSemaphoreWait *wait = port->waiters;
    port->waiters = wait->next;
    wait->result = result;
    kernel_blocker_signal(&wait->blocker, 0);
}

static uint32_t *darwin_system_send_refs(DarwinAbiState *state, uint32_t name) {
    switch (name) {
    case DARWIN_BOOTSTRAP: return &state->bootstrap_refs;
    case DARWIN_AUDIT_SESSION: return &state->audit_refs;
    case DARWIN_HOST_SELF: return &state->host_refs;
    case DARWIN_SYSTEM_CLOCK: case DARWIN_CALENDAR_CLOCK:
        return &state->clock_refs[name - DARWIN_SYSTEM_CLOCK];
    default: return NULL;
    }
}

static int darwin_port_move_member(DarwinAbiState *state, const uint64_t args[8]) {
    if (args[0] != DARWIN_TASK_SELF) return DARWIN_MACH_SEND_INVALID_DEST;
    DarwinPort *port = darwin_port(state, (uint32_t)args[1]);
    if (!port) return DARWIN_KERN_INVALID_NAME;
    if (port->kind != DARWIN_PORT_RECEIVE) return DARWIN_KERN_INVALID_RIGHT;
    DarwinPort *after = args[2] ? darwin_port(state, (uint32_t)args[2]) : NULL;
    if (args[2]) {
        if (!after) return DARWIN_KERN_INVALID_NAME;
        if (after->kind != DARWIN_PORT_SET) return DARWIN_KERN_INVALID_RIGHT;
    }
    size_t slot = port->slot;
    uint64_t member = UINT64_C(1) << (slot % 64);
    for (size_t i = 0; i < state->port_slots; ++i) {
        DarwinPort *set = darwin_port_at(state, i);
        if (set->kind == DARWIN_PORT_SET && set->members && (set->members[slot / 64] & member)) {
            set->members[slot / 64] &= ~member;
            if (port->sets) --port->sets;
        }
    }
    if (!after) return DARWIN_KERN_SUCCESS;
    return darwin_port_set_member(state, args, 1);
}

static int darwin_port_insert_send(DarwinAbiState *state, const uint64_t args[8]) {
    enum { KERN_INVALID_CAPABILITY = 20 };
    if (args[0] != DARWIN_TASK_SELF || args[1] != args[2]) return DARWIN_KERN_NOT_SUPPORTED;
    uint32_t name = (uint32_t)args[1], disposition = (uint32_t)args[3];
    if (disposition != MACH_MAKE_SEND && disposition != MACH_COPY_SEND) return DARWIN_KERN_NOT_SUPPORTED;
    DarwinPort *port = darwin_port(state, name);
    uint32_t *refs = port ? &port->send_refs : darwin_system_send_refs(state, name);
    if (!refs || (!port && !*refs)) return DARWIN_KERN_INVALID_NAME;
    if (disposition == MACH_MAKE_SEND) {
        if (!port || port->kind != DARWIN_PORT_RECEIVE) return DARWIN_KERN_INVALID_RIGHT;
        if (*refs == UINT16_MAX) return DARWIN_KERN_NO_SPACE;
    } else {
        if (port && port->kind == DARWIN_PORT_REMOTE && kernel_channel_aborted(state->channels, port->channel))
            return KERN_INVALID_CAPABILITY;
        if (!*refs) return DARWIN_KERN_INVALID_RIGHT;
    }
    // A send right already in the space takes one more user reference, up to the Mach limit.
    if (*refs < UINT16_MAX) ++*refs;
    return DARWIN_KERN_SUCCESS;
}

static int darwin_port_type(const GuestMemory *memory, DarwinAbiState *state, const uint64_t args[8]) {
    enum { TYPE_SEND = 1u << 16, TYPE_RECEIVE = 1u << 17, TYPE_SEND_ONCE = 1u << 18, TYPE_SET = 1u << 19,
           TYPE_DEAD = 1u << 20 };
    if (args[0] != DARWIN_TASK_SELF) return DARWIN_MACH_SEND_INVALID_DEST;
    uint32_t name = (uint32_t)args[1];
    const DarwinPort *port = darwin_port(state, name);
    const uint32_t *refs = darwin_system_send_refs(state, name);
    uint32_t type = 0;
    if (port) {
        if (port->kind == DARWIN_PORT_RECEIVE) type |= TYPE_RECEIVE;
        if (port->kind == DARWIN_PORT_SET) type |= TYPE_SET;
        if (port->kind == DARWIN_PORT_DEAD) type |= TYPE_DEAD;
        if (port->send_refs) type |= TYPE_SEND;
        if (port->send_once_refs) type |= TYPE_SEND_ONCE;
    } else if ((refs && *refs) || name == DARWIN_TASK_SELF || name == DARWIN_THREAD_SELF) {
        type = TYPE_SEND;
    }
    if (!type) return DARWIN_KERN_INVALID_NAME;
    return guest_copy_out(memory, args[2], &type, sizeof(type)) ?
           DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
}

static int darwin_port_mod_refs(DarwinAbiState *state, const DarwinHost *darwin, const uint64_t args[6]) {
    if (args[0] != DARWIN_TASK_SELF) return DARWIN_MACH_SEND_INVALID_DEST;
    uint32_t name = (uint32_t)args[1];
    DarwinPort *port = darwin_port(state, name);
    uint32_t *refs = port ? &port->send_refs : darwin_system_send_refs(state, name);
    if (!refs || (!port && !*refs)) return DARWIN_KERN_INVALID_NAME;
    int32_t delta = (int32_t)args[3];
    if (port && port->kind == DARWIN_PORT_DEAD) {
        if (args[2] != 4) return DARWIN_KERN_INVALID_RIGHT;
        int64_t total = (int64_t)port->dead_refs + delta;
        if (total < 0 || total > UINT16_MAX) return DARWIN_KERN_INVALID_ARGUMENT;
        if (total) port->dead_refs = (uint32_t)total;
        else *port = (DarwinPort){0};
        return DARWIN_KERN_SUCCESS;
    }
    if (args[2] == 3 && port && port->kind == DARWIN_PORT_SET) {
        if (delta == -1) {
            darwin_mach_clear(state, darwin, port);
            *port = (DarwinPort){0};
        }
        return delta == -1 || !delta ? DARWIN_KERN_SUCCESS : DARWIN_KERN_INVALID_ARGUMENT;
    }
    if (args[2] == 2 && delta == -1 && port && port->send_once_refs) {
        darwin_mach_send_once_notify(state, port);
        --port->send_once_refs;
        darwin_mach_forget_unreferenced(state, port);
        return DARWIN_KERN_SUCCESS;
    }
    if (args[2] == 1 && delta == -1 && port && port->kind == DARWIN_PORT_RECEIVE && !(port->options & 1)) {
        darwin_mach_remove_receive(state, darwin, port, port->send_refs);
        return DARWIN_KERN_SUCCESS;
    }
    if (args[2] == 0 && *refs) {
        int64_t total = (int64_t)*refs + delta;
        if (total < 0 || total > UINT16_MAX) return DARWIN_KERN_INVALID_ARGUMENT;
        *refs = (uint32_t)total;
        if (port && port->kind != DARWIN_PORT_RECEIVE && !*refs) {
            if (port->kind == DARWIN_PORT_REMOTE) {
                darwin_mach_forget_unreferenced(state, port);
                return DARWIN_KERN_SUCCESS;
            }
            if (darwin_object_port(port)) {
                darwin_object_port_drop(state, port);
                return DARWIN_KERN_SUCCESS;
            }
            while (port->waiters) darwin_semaphore_finish(port, DARWIN_KERN_TERMINATED);
            if (port->endpoint && darwin->service_release) darwin->service_release(port->endpoint);
            *port = (DarwinPort){0};
        }
        return DARWIN_KERN_SUCCESS;
    }
    return DARWIN_KERN_NOT_SUPPORTED;
}

static int darwin_semaphore_shared_try_take(Instance *instance, KernelObjectId id, int32_t *out_taken) {
    *out_taken = 0;
    if (!instance || !instance->objects || !instance->fetch_handle || !kernel_object_valid(id)) return 0;
    KernelObjectKey key;
    if (kernel_object_key(instance->objects, id, &key) || key.kind != KERNEL_OBJECT_DARWIN_SEMAPHORE) return 0;
    int64_t fd = -1;
    if (instance->fetch_handle(instance, (int64_t)key.key[0], 0, &fd)) return 0;
    size_t sz = (size_t)key.key[1];
    _Atomic int32_t *view = host_memory_map(fd, sz);
    if (view) {
        int32_t cur = atomic_load_explicit(view, memory_order_acquire);
        while (cur > 0) {
            if (atomic_compare_exchange_weak_explicit(view, &cur, cur - 1, memory_order_acq_rel, memory_order_acquire)) {
                *out_taken = 1;
                break;
            }
        }
        host_memory_unmap(view, sz);
    }
    host_memory_close(fd);
    return 1;
}

static int darwin_semaphore_shared_signal(Instance *instance, KernelObjectId id) {
    if (!instance || !instance->objects || !instance->fetch_handle || !kernel_object_valid(id)) return 0;
    KernelObjectKey key;
    if (kernel_object_key(instance->objects, id, &key) || key.kind != KERNEL_OBJECT_DARWIN_SEMAPHORE) return 0;
    int64_t fd = -1;
    if (instance->fetch_handle(instance, (int64_t)key.key[0], 0, &fd)) return 0;
    size_t sz = (size_t)key.key[1];
    _Atomic int32_t *view = host_memory_map(fd, sz);
    if (view) {
        int32_t cur = atomic_load_explicit(view, memory_order_acquire);
        while (cur < INT32_MAX &&
               !atomic_compare_exchange_weak_explicit(view, &cur, cur + 1, memory_order_acq_rel, memory_order_acquire)) {}
        host_memory_unmap(view, sz);
    }
    host_memory_close(fd);
    return 1;
}

static int darwin_semaphore_wait(const DarwinHost *darwin, DarwinAbiState *state, DarwinPort *port, int64_t deadline) {
    if (kernel_object_valid(port->object) && state && state->memory_instance) {
        for (;;) {
            int32_t taken = 0;
            if (!darwin_semaphore_shared_try_take(state->memory_instance, port->object, &taken)) break;
            if (taken) return DARWIN_KERN_SUCCESS;
            if (!darwin->unlock_before_wait || !darwin->lock_after_wait) return DARWIN_KERN_NOT_SUPPORTED;
            int64_t now = kernel_clock_monotonic_ns();
            if (deadline >= 0 && now >= deadline) return DARWIN_KERN_OPERATION_TIMED_OUT;
            int64_t slice = now + 5000000; // 5ms cross-process wake poll
            if (deadline >= 0 && deadline < slice) slice = deadline;
            DarwinSemaphoreWait wait = {.result = -1};
            kernel_blocker_init(&wait.blocker);
            DarwinSemaphoreWait **tail = &port->waiters;
            while (*tail) tail = &(*tail)->next;
            *tail = &wait;
            kernel_darwin_wait_unlock(kernel_current, darwin);
            int status = kernel_blocker_wait_interruptible(&wait.blocker, slice);
            kernel_darwin_wait_lock(kernel_current, darwin);
            if (wait.result < 0) {
                DarwinSemaphoreWait **entry = &port->waiters;
                while (*entry != &wait) entry = &(*entry)->next;
                *entry = wait.next;
                kernel_blocker_destroy(&wait.blocker);
                if (status != -LINUX_ETIMEDOUT) {
                    return (kernel_current && atomic_load_explicit(&kernel_current->process->freezing, memory_order_acquire))
                               ? -LINUX_ERESTARTNOINTR
                               : DARWIN_KERN_ABORTED;
                }
                continue;
            }
            kernel_blocker_destroy(&wait.blocker);
            return wait.result;
        }
    }
    if (port->count) {
        --port->count;
        return DARWIN_KERN_SUCCESS;
    }
    if (!darwin->unlock_before_wait || !darwin->lock_after_wait) return DARWIN_KERN_NOT_SUPPORTED;

    DarwinSemaphoreWait wait = {.result = -1};
    kernel_blocker_init(&wait.blocker);
    DarwinSemaphoreWait **tail = &port->waiters;
    while (*tail) tail = &(*tail)->next;
    *tail = &wait;
    kernel_darwin_wait_unlock(kernel_current, darwin);
    int status = kernel_blocker_wait_interruptible(&wait.blocker, deadline);
    kernel_darwin_wait_lock(kernel_current, darwin);
    if (wait.result < 0) {
        DarwinSemaphoreWait **entry = &port->waiters;
        while (*entry != &wait) entry = &(*entry)->next;
        *entry = wait.next;
        wait.result = status == -LINUX_ETIMEDOUT ? DARWIN_KERN_OPERATION_TIMED_OUT
                    : (kernel_current && atomic_load_explicit(&kernel_current->process->freezing, memory_order_acquire))
                          ? -LINUX_ERESTARTNOINTR
                          : DARWIN_KERN_ABORTED;
    }
    kernel_blocker_destroy(&wait.blocker);
    return wait.result;
}

static int darwin_semaphore_trap(const DarwinHost *darwin, DarwinAbiState *state,
                                 int64_t number, const uint64_t args[8]) {
    DarwinPort *port = darwin_port(state, (uint32_t)args[0]);
    if (!port || port->kind != DARWIN_PORT_SEMAPHORE) return DARWIN_KERN_INVALID_NAME;
    if (number == -33) {
        if (port->waiters) {
            darwin_semaphore_finish(port, DARWIN_KERN_SUCCESS);
        } else if (kernel_object_valid(port->object) && state->memory_instance) {
            darwin_semaphore_shared_signal(state->memory_instance, port->object);
        } else {
            if (port->count == INT32_MAX) return DARWIN_KERN_NO_SPACE;
            ++port->count;
        }
        return DARWIN_KERN_SUCCESS;
    }

    int64_t deadline = -1;
    if (number == -38) {
        uint32_t sec = (uint32_t)args[1];
        int32_t nsec = (int32_t)args[2];
        if (nsec < 0 || nsec >= 1000000000) return DARWIN_KERN_INVALID_ARGUMENT;
        int64_t duration = (int64_t)sec * 1000000000 + (int64_t)nsec;
        int64_t now = kernel_clock_monotonic_ns();
        deadline = now > INT64_MAX - duration ? INT64_MAX : now + duration;
    }
    return darwin_semaphore_wait(darwin, state, port, deadline);
}

static int64_t darwin_identitysvc(const DarwinHost *darwin, const uint64_t args[8]) {
    enum {
        KAUTH_EXTLOOKUP_REGISTER = 0,
        KAUTH_EXTLOOKUP_RESULT = 1,
        KAUTH_EXTLOOKUP_WORKER = 2,
        KAUTH_EXTLOOKUP_DEREGISTER = 4,
    };
    int opcode = (int)args[0];
    if (opcode == KAUTH_EXTLOOKUP_REGISTER || opcode == KAUTH_EXTLOOKUP_DEREGISTER) return 0;
    if (opcode & (KAUTH_EXTLOOKUP_WORKER | KAUTH_EXTLOOKUP_RESULT)) {
        if (!darwin->unlock_before_wait || !darwin->lock_after_wait) return -LINUX_EOPNOTSUPP;
        KernelThreadBlocker blocker;
        kernel_blocker_init(&blocker);
        kernel_darwin_wait_unlock(kernel_current, darwin);
        int status = kernel_blocker_wait_interruptible(&blocker, -1);
        kernel_darwin_wait_lock(kernel_current, darwin);
        kernel_blocker_destroy(&blocker);
        return status < 0 ? status : -LINUX_EINTR;
    }
    return -LINUX_EINVAL;
}

static int darwin_semwait_signal(const DarwinHost *darwin, DarwinAbiState *state, const uint64_t args[8]) {
    DarwinPort *port = darwin_port(state, (uint32_t)args[0]);
    if (!port || port->kind != DARWIN_PORT_SEMAPHORE) return -LINUX_EINVAL;
    const int64_t sec = (int64_t)args[4];
    const int32_t nsec = (int32_t)args[5];
    const int64_t billion = 1000000000;
    int64_t deadline = -1;
    if (args[2]) {
        if (sec < 0 || nsec < 0 || nsec >= billion) return -LINUX_EINVAL;
        int64_t limit = sec > (INT64_MAX - nsec) / billion ? INT64_MAX : sec * billion + nsec;
        if (!args[3]) {
            int64_t wall = kernel_clock_realtime_ns();
            limit = limit > wall ? limit - wall : 0;
        }
        int64_t now = kernel_clock_monotonic_ns();
        deadline = limit > INT64_MAX - now ? INT64_MAX : now + limit;
    }
    if (args[1]) {
        uint64_t unlock[8] = {args[1]};
        if (darwin_semaphore_trap(darwin, state, -33, unlock)) return -LINUX_EINVAL;
    }
    switch (darwin_semaphore_wait(darwin, state, port, deadline)) {
    case DARWIN_KERN_SUCCESS: return 0;
    case DARWIN_KERN_OPERATION_TIMED_OUT: return -LINUX_ETIMEDOUT;
    case DARWIN_KERN_ABORTED: return -LINUX_EINTR;
    default: return -LINUX_EINVAL;
    }
}

static int darwin_port_reply(const GuestMemory *memory, uint64_t address, uint32_t local,
                             uint32_t port, int32_t id) {
    DarwinMachPortReply reply = {
        .header = {.bits = 0x80000000u | (18u << 8), .size = offsetof(DarwinMachPortReply, trailer_type),
                   .local_port = local, .id = id},
        .descriptors = 1, .port = port, .disposition = 17, .trailer_size = 8,
    };
    return guest_copy_out(memory, address, &reply, sizeof(reply)) ?
           DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
}

static int darwin_channel_reply(KernelTask *task, uint64_t address, uint32_t local, int32_t id,
                                uint32_t channel) {
    const GuestMemory *memory = task->process->memory;
    DarwinAbiState *state = &task->process->darwin;
    if (!channel) return darwin_port_reply(memory, address, local, DARWIN_MACH_PORT_NULL, id);
    Instance *instance = task->process->instance;
    if (!instance || !instance->channels || kernel_channel_aborted(instance->channels, channel))
        return darwin_port_reply(memory, address, local, UINT32_MAX, id); // MACH_PORT_DEAD
    state->channels = instance->channels;
    state->memory_instance = instance;
    uint32_t name = darwin_mach_import_send(state, channel);
    if (!name) return DARWIN_KERN_NO_SPACE;
    int result = darwin_port_reply(memory, address, local, name, id);
    if (result) {
        DarwinPort *port = darwin_port(state, name);
        --port->send_refs;
        darwin_mach_forget_unreferenced(state, port);
    }
    return result;
}

static int darwin_semaphore_create(KernelTask *task, const GuestMemory *memory, DarwinAbiState *state, uint64_t address,
                                   uint32_t local, uint32_t sent, uint32_t capacity) {
    if (sent != sizeof(DarwinSemaphoreRequest) || capacity < sizeof(DarwinMachPortReply))
        return DARWIN_KERN_INVALID_ARGUMENT;
    DarwinSemaphoreRequest request;
    if (guest_copy_in(memory, address, &request, sizeof(request)) ||
        guest_memory_prefix(memory, (GuestAddress){address}, sizeof(DarwinMachPortReply), GUEST_WRITE) !=
            sizeof(DarwinMachPortReply)) return DARWIN_KERN_INVALID_ADDRESS;
    if ((request.policy & ~0x87) || request.value < 0) return DARWIN_KERN_INVALID_ARGUMENT;
    uint32_t name = darwin_receive_port(state, 0, 0, 0);
    if (!name) return DARWIN_KERN_NO_SPACE;
    DarwinPort *port = darwin_port(state, name);
    int error = darwin_port_reply(memory, address, local, name, 3518);
    if (error) {
        *port = (DarwinPort){0};
        return error;
    }
    port->kind = DARWIN_PORT_SEMAPHORE;
    port->send_refs = 1;
    port->count = request.value;
    Instance *instance = task ? task->process->instance : NULL;
    if (instance && instance->objects && instance->hold_handle && instance->fetch_handle) {
        size_t page_size = memory ? (size_t)memory->page_size : 16384u;
        int64_t handle = -1;
        if (!host_memory_create(page_size, &handle)) {
            _Atomic int32_t *view = host_memory_map(handle, page_size);
            int err = view ? host_memory_grow(handle, view, 0, page_size) : -LINUX_ENOMEM;
            if (!err) atomic_store_explicit(view, request.value, memory_order_release);
            if (view) host_memory_unmap(view, page_size);
            KernelObjectKey key;
            KernelObjectId obj_id = {0};
            if (!err) err = kernel_instance_register_darwin_backing(instance, KERNEL_OBJECT_DARWIN_SEMAPHORE,
                                                                    handle, page_size, &key, &obj_id);
            host_memory_close(handle);
            if (!err && !kernel_object_darwin_memory_reference(instance->objects, obj_id)) {
                kernel_object_put(instance->objects, obj_id);
                port->object = obj_id;
                state->memory_instance = instance;
            } else if (kernel_object_valid(obj_id)) {
                kernel_object_put(instance->objects, obj_id);
            }
        }
    }
    return DARWIN_KERN_SUCCESS;
}

// A notification right belongs to the instance, not the registrant's name
// space. Generation-tagged channel handles survive a receive-right transfer.
static int darwin_calendar_watch(Instance *instance, uint32_t channel, unsigned type) {
    KernelDarwinHostPorts *ports = instance->darwin_host_ports;
    if (!ports || !(atomic_load(&ports->calendar_mask) & (1u << type))) return DARWIN_KERN_NOT_SUPPORTED;
    unsigned slot = KERNEL_DARWIN_CALENDAR_WATCHES;
    kernel_channel_lock(instance->channels);
    for (unsigned i = 0; i < KERNEL_DARWIN_CALENDAR_WATCHES; ++i) {
        uint32_t other = ports->calendar[i].channel;
        if (other == channel) {
            kernel_channel_unlock(instance->channels);
            return DARWIN_KERN_INVALID_CAPABILITY;
        }
        if (slot == KERNEL_DARWIN_CALENDAR_WATCHES && (!other || kernel_channel_is_dead(instance->channels, other)))
            slot = i;
    }
    if (slot < KERNEL_DARWIN_CALENDAR_WATCHES) {
        ports->calendar[slot].type = type;
        ports->calendar[slot].channel = channel;
    }
    kernel_channel_unlock(instance->channels);
    return slot < KERNEL_DARWIN_CALENDAR_WATCHES ? 0 : DARWIN_KERN_NO_SPACE;
}

void kernel_darwin_calendar_changed(Instance *instance, unsigned type) {
    KernelDarwinHostPorts *ports = instance->darwin_host_ports;
    if (type > 1 || !ports || !instance->channels) return;
    uint32_t destinations[KERNEL_DARWIN_CALENDAR_WATCHES];
    unsigned count = 0;
    // Detach the whole batch before delivery. A receiver may immediately rearm.
    kernel_channel_lock(instance->channels);
    for (unsigned i = 0; i < KERNEL_DARWIN_CALENDAR_WATCHES; ++i) {
        if (!ports->calendar[i].channel || ports->calendar[i].type != type) continue;
        destinations[count++] = ports->calendar[i].channel;
        ports->calendar[i].channel = 0;
    }
    kernel_channel_unlock(instance->channels);
    DarwinMachEnvelope message = {
        .header = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = sizeof(DarwinMachHeader), .id = 950 + (int)type},
    };
    KernelChannelPart part = {&message, sizeof(message)};
    for (unsigned i = 0; i < count; ++i)
        (void)kernel_channel_try_send_urgent(instance->channels, destinations[i], &part, 1, 0);
}

static int darwin_calendar_rpc(KernelTask *task, uint64_t send_address, uint64_t receive_address,
                               uint32_t local, uint32_t sent, uint32_t capacity) {
    const GuestMemory *memory = task->process->memory;
    struct {
        DarwinMachHeader header;
        uint32_t descriptors;
        DarwinMachPortDescriptor port;
        uint8_t ndr[8];
        uint32_t type;
    } request;
    if (sent != sizeof(request) || capacity < sizeof(DarwinMachStatusReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, send_address, &request, sizeof(request))) return DARWIN_KERN_INVALID_ADDRESS;
    if (!(request.header.bits & 0x80000000u) || request.descriptors != 1 || request.port.type ||
        request.port.disposition != MACH_MAKE_SEND_ONCE) return MACH_SEND_INVALID_RIGHT;
    DarwinPort *port = kernel_darwin_receive_port(&task->process->darwin, request.port.name);
    if (!port && request.port.name && request.port.name != UINT32_MAX) return MACH_SEND_INVALID_RIGHT;
    int status = request.type > 1 ? DARWIN_KERN_INVALID_ARGUMENT : DARWIN_KERN_INVALID_CAPABILITY;
    if (port) {
        int error = darwin_mach_export(task, port);
        if (error) return error;
        if (request.type <= 1) status = darwin_calendar_watch(task->process->instance, port->channel, request.type);
        if (status) darwin_mach_send_once_notify_channel(task->process->darwin.channels, port->channel);
    }
    DarwinMachStatusReply reply = {
        .header = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                   .local_port = local, .id = 317},
        .ndr = {[4] = 1}, .result = status, .trailer_size = 8,
    };
    return guest_copy_out(memory, receive_address, &reply, sizeof(reply)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
}

static int darwin_port_get_attributes_trap(const GuestMemory *memory, DarwinAbiState *state, const uint64_t args[6]) {
    enum { LIMITS_INFO = 1, RECEIVE_STATUS = 2, DNREQUESTS_SIZE = 3, INFO_EXT = 5 };
    if (args[0] != DARWIN_TASK_SELF) return DARWIN_MACH_SEND_INVALID_DEST;
    const DarwinPort *port = kernel_darwin_receive_port(state, (uint32_t)args[1]);
    if (!port) return DARWIN_KERN_INVALID_RIGHT;
    uint32_t count = 0;
    if (guest_copy_in(memory, args[4], &count, sizeof(count))) return DARWIN_KERN_INVALID_ADDRESS;
    uint32_t words[17] = {0};
    uint32_t needed = 0;
    if (args[2] == LIMITS_INFO) {
        needed = 1;
        words[0] = port->queue_limit ? port->queue_limit : 5;
    } else if (args[2] == RECEIVE_STATUS) {
        needed = 10;
        words[0] = port->sets ? 1u : 0u;
        words[2] = port->make_send_count;
        words[3] = port->queue_limit ? port->queue_limit : 5;
        words[4] = port->message_count;
        words[5] = port->send_once_refs;
        // A queued send-once message still owns its destination right until receive.
        for (DarwinMachPacket *packet = port->messages; packet; packet = packet->next)
            if (((packet->header.bits >> 8) & 255u) == MACH_MOVE_SEND_ONCE) ++words[5];
        Instance *instance = state->memory_instance;
        if (port->channel && instance && instance->darwin_host_ports) {
            kernel_channel_lock(instance->channels);
            for (unsigned i = 0; i < KERNEL_DARWIN_CALENDAR_WATCHES; ++i)
                if (instance->darwin_host_ports->calendar[i].channel == port->channel) ++words[5];
            kernel_channel_unlock(instance->channels);
        }
        words[6] = port->send_refs ? 1u : 0u;
    } else if (args[2] == DNREQUESTS_SIZE) {
        needed = 1;
    } else if (args[2] == INFO_EXT) {
        needed = 17;
        words[3] = port->queue_limit ? port->queue_limit : 5;
        words[4] = port->message_count;
    } else {
        return DARWIN_KERN_INVALID_ARGUMENT;
    }
    if (count < needed) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_out(memory, args[3], words, needed * sizeof(uint32_t)) ||
        guest_copy_out(memory, args[4], &needed, sizeof(needed)))
        return DARWIN_KERN_INVALID_ADDRESS;
    return DARWIN_KERN_SUCCESS;
}

static int darwin_port_set_attributes(KernelTask *task, const DarwinHost *darwin,
                                      uint64_t address, uint32_t local, uint32_t sent, uint32_t capacity) {
    enum {
        MACH_PORT_LIMITS_INFO = 1, MACH_PORT_DNREQUESTS_SIZE = 3,
        MACH_PORT_TEMPOWNER = 4, MACH_PORT_IMPORTANCE_RECEIVER = 5,
        MACH_PORT_DENAP_RECEIVER = 6, MACH_PORT_SERVICE_THROTTLED = 9,
        KERN_INVALID_VALUE = 18, MAX_INFO_WORDS = 17,
    };
    struct PortLimitsRequest {
        DarwinMachHeader header;
        uint8_t ndr[8];
        uint32_t name, flavor, count, limit;
    } request = {0};
    const size_t prefix = offsetof(struct PortLimitsRequest, limit);
    const GuestMemory *memory = task->process->memory;
    if (sent < prefix || capacity < sizeof(DarwinMachStatusReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, address, &request, prefix)) return DARWIN_KERN_INVALID_ADDRESS;
    if (request.count > MAX_INFO_WORDS || sent != prefix + sizeof(uint32_t) * request.count)
        return DARWIN_KERN_INVALID_ARGUMENT;

    DarwinMachStatusReply reply = {
        .header = {.bits = 18u << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                   .local_port = local, .id = request.header.id + 100},
        .ndr = {[4] = 1}, .trailer_size = 8,
    };
    DarwinPort *port = darwin_port(&task->process->darwin, request.name);
    if (request.name == 0 || request.name == UINT32_MAX) reply.result = DARWIN_KERN_INVALID_RIGHT;
    else if (!port) reply.result = DARWIN_KERN_INVALID_NAME;
    else if (port->kind != DARWIN_PORT_RECEIVE) reply.result = DARWIN_KERN_INVALID_RIGHT;
    else if (request.flavor == MACH_PORT_LIMITS_INFO) {
        if (!request.count) reply.result = DARWIN_KERN_FAILURE;
        else if (guest_copy_in(memory, address + prefix, &request.limit, sizeof(request.limit)))
            return DARWIN_KERN_INVALID_ADDRESS;
        else if (request.limit > DARWIN_MACH_PORT_QLIMIT_MAX) reply.result = KERN_INVALID_VALUE;
    } else if (request.flavor == MACH_PORT_DNREQUESTS_SIZE ||
               request.flavor == MACH_PORT_TEMPOWNER ||
               request.flavor == MACH_PORT_IMPORTANCE_RECEIVER ||
               request.flavor == MACH_PORT_DENAP_RECEIVER ||
               request.flavor == MACH_PORT_SERVICE_THROTTLED) {
        reply.result = DARWIN_KERN_SUCCESS;
    } else {
        reply.result = DARWIN_KERN_NOT_SUPPORTED;
    }
    if (guest_copy_out(memory, address, &reply, sizeof(reply))) return DARWIN_KERN_INVALID_ADDRESS;
    if (!reply.result && request.flavor == MACH_PORT_LIMITS_INFO) {
        // Lowering the limit constrains future sends. It never discards already queued messages.
        port->queue_limit = request.limit;
        if (port->channel_owner) {
            task->process->darwin.mach_poll_dirty = 1;
            kernel_darwin_poll_mach(task, darwin);
        }
    }
    return DARWIN_KERN_SUCCESS;
}

static int darwin_port_is_connection_for_service(const GuestMemory *memory, DarwinAbiState *state,
                                                 uint64_t address, uint32_t local, uint32_t sent,
                                                 uint32_t capacity) {
    typedef struct {
        DarwinMachHeader header;
        uint8_t ndr[8];
        int32_t result;
        uint32_t filter_policy_low, filter_policy_high;
        uint32_t trailer_type, trailer_size;
    } ConnectionReply;
    struct {
        DarwinMachHeader header;
        uint8_t ndr[8];
        uint32_t connection_port, service_port;
    } request;
    if (sent != sizeof(request) || capacity < sizeof(ConnectionReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return DARWIN_KERN_INVALID_ADDRESS;
    const DarwinPort *connection = darwin_port(state, request.connection_port);
    const DarwinPort *service = darwin_port(state, request.service_port);
    ConnectionReply response = {
        .header = {.bits = 18u << 8, .size = offsetof(ConnectionReply, trailer_type),
                   .local_port = local, .id = request.header.id + 100},
        .ndr = {[4] = 1},
        .result = (connection && service) ? DARWIN_KERN_SUCCESS : DARWIN_KERN_INVALID_NAME,
        .trailer_size = 8,
    };
    return guest_copy_out(memory, address, &response, sizeof(response)) ?
        DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
}

static int darwin_port_assert_guard(const GuestMemory *memory, DarwinAbiState *state, uint64_t address,
                                    uint32_t local, uint32_t sent, uint32_t capacity) {
    struct {
        DarwinMachHeader header;
        uint8_t ndr[8];
        uint32_t name, flavor, count, guard_low, guard_high;
    } request;
    if (sent != sizeof(request) || capacity < sizeof(DarwinMachStatusReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return DARWIN_KERN_INVALID_ADDRESS;
    enum { GUARDED = 1, STRICT = 0x20, MACH_PORT_GUARD_INFO = 8 };
    const DarwinPort *port = kernel_darwin_receive_port(state, request.name);
    uint64_t guard = (uint64_t)request.guard_high << 32 | request.guard_low;
    DarwinMachStatusReply response = {
        .header = {.bits = 18u << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                   .local_port = local, .id = request.header.id + 100},
        .ndr = {[4] = 1}, .trailer_size = 8,
    };
    if (request.flavor != MACH_PORT_GUARD_INFO || request.count != 2) response.result = DARWIN_KERN_INVALID_ARGUMENT;
    else if (!port) response.result = DARWIN_KERN_INVALID_RIGHT;
    else if ((port->options & (GUARDED | STRICT)) != (GUARDED | STRICT) || port->guard != guard)
        response.result = DARWIN_KERN_INVALID_ARGUMENT;
    return guest_copy_out(memory, address, &response, sizeof(response)) ?
        DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
}

static int darwin_semaphore_destroy(const GuestMemory *memory, DarwinAbiState *state, uint64_t address,
                                    uint32_t local, uint32_t sent, uint32_t capacity) {
    struct { DarwinMachHeader header; uint32_t count; DarwinMachPortDescriptor semaphore; } request;
    if (sent != sizeof(request) || capacity < sizeof(DarwinMachStatusReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return DARWIN_KERN_INVALID_ADDRESS;
    DarwinPort *port = darwin_port(state, request.semaphore.name);
    if (request.count != 1 || request.semaphore.type || request.semaphore.disposition != MACH_MOVE_SEND ||
        !port || port->kind != DARWIN_PORT_SEMAPHORE || !port->send_refs) return MACH_SEND_INVALID_RIGHT;
    DarwinMachStatusReply response = {
        .header = {.bits = 18u << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                   .local_port = local, .id = request.header.id + 100},
        .ndr = {[4] = 1}, .trailer_size = 8,
    };
    if (guest_copy_out(memory, address, &response, sizeof(response))) return DARWIN_KERN_INVALID_ADDRESS;
    while (port->waiters) darwin_semaphore_finish(port, DARWIN_KERN_TERMINATED);
    if (darwin_object_port(port)) darwin_object_port_drop(state, port);
    else *port = (DarwinPort){0};
    return DARWIN_KERN_SUCCESS;
}

static int darwin_host_info_rpc(KernelTask *task, const DarwinHost *darwin, uint64_t send_address,
                                uint64_t receive_address, uint32_t local, uint32_t sent, uint32_t capacity) {
    const GuestMemory *memory = task->process->memory;
    DarwinHostInfoRequest request;
    if (sent != sizeof(request) || capacity < sizeof(DarwinMachStatusReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, send_address, &request, sizeof(request))) return DARWIN_KERN_INVALID_ADDRESS;
    uint32_t count;
    switch (request.flavor) {
    case 1: count = request.count >= 12 ? 12 : 5; break; // HOST_BASIC_INFO or its legacy prefix
    case 3: count = 2; break;                            // HOST_SCHED_INFO
    case 5: count = 8; break;                            // HOST_PRIORITY_INFO
    case 12: count = 2; break;                           // HOST_PREFERRED_USER_ARCH
    default:
        task->process->darwin.unsupported_host_flavor = request.flavor;
        return DARWIN_KERN_NOT_SUPPORTED;
    }
    if (request.count < count) {
        DarwinMachStatusReply error = {
            .header = {.bits = 18u << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                       .local_port = local, .id = 300},
            .ndr = {[4] = 1}, .result = DARWIN_KERN_FAILURE, .trailer_size = 8,
        };
        return guest_copy_out(memory, receive_address, &error, sizeof(error)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    uint32_t size = offsetof(DarwinHostInfoReply, words) + count * sizeof(int32_t);
    if (capacity < size + 8) return DARWIN_KERN_INVALID_ARGUMENT;
    DarwinHostInfoReply reply = {
        .header = {.bits = 18u << 8, .size = size, .local_port = local, .id = 300},
        .ndr = {[4] = 1}, .count = count,
    };
    if (!darwin->read_host_info || darwin->read_host_info(request.flavor, reply.words))
        return DARWIN_KERN_NOT_SUPPORTED;
    reply.words[count] = 0;
    reply.words[count + 1] = 8;
    return guest_copy_out(memory, receive_address, &reply, size + 8) ? DARWIN_KERN_INVALID_ADDRESS : 0;
}

// mach_host.defs 216 and 219 share a request format. The host chooses
// the revision based on the word count (not the receive buffer size).
static int darwin_host_statistics_rpc(const GuestMemory *memory, const DarwinHost *darwin,
                                      uint64_t address, uint64_t receive_address, uint32_t local, uint32_t sent,
                                      uint32_t capacity, int32_t id) {
    DarwinHostInfoRequest request;
    if (sent != sizeof(request) || capacity < sizeof(DarwinMachStatusReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return DARWIN_KERN_INVALID_ADDRESS;
    int wide = id == 219;
    uint32_t limit = wide ? 256 : 68;
    if (request.count < limit) limit = request.count;
    struct {
        DarwinMachHeader header;
        uint8_t ndr[8];
        int32_t result;
        uint32_t count;
        int32_t words[256 + 2];
    } reply = {
        .header = {.bits = 18u << 8, .local_port = local, .id = id + 100},
        .ndr = {[4] = 1}, .count = limit,
    };
    int status = DARWIN_KERN_INVALID_ARGUMENT;
    // Load averages, VM and CPU counters, plus the two 64-bit extensions.
    if (request.flavor >= 1 && request.flavor <= (wide ? 5 : 3)) {
        if (!darwin->read_host_statistics) return DARWIN_KERN_NOT_SUPPORTED;
        status = darwin->read_host_statistics(wide, request.flavor, reply.words, &reply.count);
    }
    if (status) {
        DarwinMachStatusReply error = {
            .header = {.bits = 18u << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                       .local_port = local, .id = id + 100},
            .ndr = {[4] = 1}, .result = status, .trailer_size = 8,
        };
        return guest_copy_out(memory, receive_address, &error, sizeof(error)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    if (reply.count > limit) return DARWIN_KERN_FAILURE;
    uint32_t size = offsetof(DarwinHostInfoReply, words) + reply.count * sizeof(int32_t);
    if (capacity < size + 8) return DARWIN_KERN_INVALID_ARGUMENT;
    reply.header.size = size;
    reply.words[reply.count + 1] = 8;
    return guest_copy_out(memory, receive_address, &reply, size + 8) ? DARWIN_KERN_INVALID_ADDRESS : 0;
}

static int darwin_host_clock_rpc(const GuestMemory *memory, DarwinAbiState *state, uint64_t address,
                                 uint32_t local, uint32_t sent, uint32_t capacity) {
    if (sent != sizeof(DarwinMachIntRequest) || capacity < sizeof(DarwinMachPortReply))
        return DARWIN_KERN_INVALID_ARGUMENT;
    DarwinMachIntRequest request;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return DARWIN_KERN_INVALID_ADDRESS;
    uint32_t clock_id = (uint32_t)request.value;
    if (clock_id >= 2) return DARWIN_KERN_INVALID_ARGUMENT;
    uint32_t *refs = &state->clock_refs[clock_id];
    if (*refs == UINT16_MAX) return DARWIN_KERN_NO_SPACE;
    int result = darwin_port_reply(memory, address, local, DARWIN_SYSTEM_CLOCK + clock_id, 306);
    if (!result) ++*refs;
    return result;
}

_Static_assert((int)DARWIN_HOST_LAST_USER_PORT < (int)KERNEL_DARWIN_HOST_PORTS, "Darwin host special port table");

static uint32_t darwin_host_port_channel(const KernelTask *task, unsigned which) {
    const Instance *instance = task->process->instance;
    return instance && instance->darwin_host_ports ? atomic_load(&instance->darwin_host_ports->channels[which]) : 0;
}

static int darwin_host_special_port(KernelTask *task, uint64_t address,
                                    uint32_t local, uint32_t sent, uint32_t capacity) {
    const GuestMemory *memory = task->process->memory;
    DarwinAbiState *state = &task->process->darwin;
    DarwinHostInfoRequest request;
    if (sent != sizeof(request) || capacity < sizeof(DarwinMachPortReply))
        return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return DARWIN_KERN_INVALID_ADDRESS;
    if (request.flavor != DARWIN_HOST_LOCAL_NODE) return DARWIN_KERN_NOT_SUPPORTED;
    if (request.count >= DARWIN_HOST_FIRST_USER_PORT && request.count <= DARWIN_HOST_LAST_USER_PORT)
        return darwin_channel_reply(task, address, local, 512, darwin_host_port_channel(task, request.count));
    if (request.count != DARWIN_HOST_PORT) return DARWIN_KERN_NOT_SUPPORTED;
    if (state->host_refs == UINT16_MAX) return DARWIN_KERN_NO_SPACE;
    int result = darwin_port_reply(memory, address, local, DARWIN_HOST_SELF, 512);
    if (!result) ++state->host_refs;
    return result;
}

static int darwin_exception_ports_get(const GuestMemory *memory, uint64_t address,
                                      uint32_t local, uint32_t sent, uint32_t capacity, uint32_t id) {
    enum { EXCEPTION_PORT_SLOTS = 32 };
    typedef struct {
        DarwinMachHeader header;
        uint32_t descriptors;
        DarwinMachPortDescriptor handlers[EXCEPTION_PORT_SLOTS];
        uint8_t ndr[8];
        uint32_t masks;
        uint32_t trailer_type, trailer_size;
    } ExceptionPortsReply;
    if (sent != sizeof(DarwinMachIntRequest) || capacity < sizeof(ExceptionPortsReply))
        return DARWIN_KERN_INVALID_ARGUMENT;
    // This guest has no active exception handlers installed on host/task/thread.
    ExceptionPortsReply reply = {
        .header = {.bits = 0x80000000u | 18u << 8, .size = offsetof(ExceptionPortsReply, trailer_type),
                   .local_port = local, .id = (int32_t)id + 100},
        .descriptors = EXCEPTION_PORT_SLOTS, .ndr = {[4] = 1}, .trailer_size = 8,
    };
    return guest_copy_out(memory, address, &reply, sizeof(reply)) ?
        DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
}

static int darwin_exception_ports_set(const GuestMemory *memory, uint64_t address,
                                      uint32_t local, uint32_t capacity, uint32_t id) {
    if (capacity < sizeof(DarwinMachStatusReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    const DarwinMachStatusReply reply = {
        .header = {.bits = 18u << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                   .local_port = local, .id = (int32_t)id + 100},
        .ndr = {[4] = 1}, .trailer_size = 8,
    };
    return guest_copy_out(memory, address, &reply, sizeof(reply)) ?
        DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
}

static int darwin_task_voucher(const GuestMemory *memory, DarwinAbiState *state, const uint64_t args[8]) {
    enum { MACH_VOUCHER_ATTR_KEY_BANK = 3, MACH_VOUCHER_BANK_TASK = 610 };
    uint32_t recipe[4];
    if (args[0] != DARWIN_HOST_SELF || !state->host_refs) return DARWIN_MACH_SEND_INVALID_DEST;
    if (args[2] != sizeof(recipe)) return DARWIN_KERN_NOT_SUPPORTED;
    if (guest_copy_in(memory, args[1], recipe, sizeof(recipe))) return DARWIN_KERN_INVALID_ADDRESS;
    if (recipe[0] != MACH_VOUCHER_ATTR_KEY_BANK || recipe[1] != MACH_VOUCHER_BANK_TASK || recipe[2] || recipe[3])
        return DARWIN_KERN_NOT_SUPPORTED;
    uint32_t name = darwin_receive_port(state, 0, 0, 0);
    if (!name) return DARWIN_KERN_NO_SPACE;
    DarwinPort *port = darwin_port(state, name);
    if (guest_copy_out(memory, args[3], &name, sizeof(name))) {
        *port = (DarwinPort){0};
        return DARWIN_KERN_INVALID_ADDRESS;
    }
    port->kind = DARWIN_PORT_VOUCHER;
    port->send_refs = 1;
    return DARWIN_KERN_SUCCESS;
}

static int darwin_voucher_rpc(const GuestMemory *memory, uint64_t address,
                              uint32_t local, uint32_t sent, uint32_t capacity) {
    enum { MACH_VOUCHER_ATTR_KEY_BANK = 3, BANK_CAN_USE_ARBITRARY_PERSONAS = 4 };
    struct {
        DarwinMachHeader header;
        uint8_t ndr[8];
        uint32_t key, command, in_cnt;
    } req_head;
    if (sent < sizeof(req_head) + 4 || capacity < sizeof(DarwinMachStatusReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, address, &req_head, sizeof(req_head))) return DARWIN_KERN_INVALID_ADDRESS;
    if (req_head.in_cnt > sent - sizeof(req_head) - 4) return DARWIN_KERN_INVALID_ARGUMENT;
    uint32_t padded_in = (req_head.in_cnt + 3u) & ~3u;
    if (padded_in > sent - sizeof(req_head) - 4) return DARWIN_KERN_INVALID_ARGUMENT;
    uint32_t out_max = 0;
    if (guest_copy_in(memory, address + sizeof(req_head) + padded_in, &out_max, sizeof(out_max)))
        return DARWIN_KERN_INVALID_ADDRESS;
    if (req_head.key == MACH_VOUCHER_ATTR_KEY_BANK && req_head.command == BANK_CAN_USE_ARBITRARY_PERSONAS) {
        typedef struct {
            DarwinMachHeader header;
            uint8_t ndr[8];
            int32_t ret_code;
            uint32_t out_cnt;
            uint32_t value;
        } VoucherCmdReply;
        if (out_max < sizeof(uint32_t) || capacity < sizeof(VoucherCmdReply)) return DARWIN_KERN_NO_SPACE;
        VoucherCmdReply reply = {
            .header = {.bits = 18u << 8, .size = sizeof(VoucherCmdReply), .local_port = local, .id = 5503},
            .ndr = {[4] = 1}, .out_cnt = sizeof(uint32_t), .value = 0,
        };
        return guest_copy_out(memory, address, &reply, sizeof(reply)) ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
    }
    DarwinMachStatusReply err = {
        .header = {.bits = 18u << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                   .local_port = local, .id = 5503},
        .ndr = {[4] = 1}, .result = DARWIN_KERN_NOT_SUPPORTED, .trailer_size = 8,
    };
    return guest_copy_out(memory, address, &err, sizeof(err))
        ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
}

// Register send rights to three task-local ports. A stored right is separate from the sender's
// user references. Destroying its receive right invalidates the stored right as well.
static int darwin_register_ports(KernelTask *task, uint64_t address,
                                 uint32_t local, uint32_t sent, uint32_t capacity) {
    const GuestMemory *memory = task->process->memory;
    DarwinAbiState *state = &task->process->darwin;
    struct {
        DarwinMachHeader header;
        uint32_t descriptors;
        DarwinMachPortDescriptor port[3];
    } request;
    if (sent != sizeof(request) || capacity < sizeof(DarwinMachStatusReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return DARWIN_KERN_INVALID_ADDRESS;
    if (request.descriptors != 3) return MACH_SEND_INVALID_DATA;
    uint32_t names[3];
    for (size_t i = 0; i < 3; ++i) {
        const DarwinMachPortDescriptor *descriptor = &request.port[i];
        if (descriptor->type || descriptor->disposition != MACH_COPY_SEND) return MACH_SEND_INVALID_RIGHT;
        names[i] = descriptor->name;
        if (!names[i]) continue;
        DarwinPort *port = darwin_port(state, names[i]);
        if (!port || !port->send_refs || (port->kind != DARWIN_PORT_RECEIVE && port->kind != DARWIN_PORT_REMOTE))
            return MACH_SEND_INVALID_RIGHT;
    }
    if (task->process->instance && task->process->instance->channels) {
        for (size_t i = 0; i < 3; ++i) {
            DarwinPort *port = kernel_darwin_receive_port(state, names[i]);
            if (!port) continue;
            int error = darwin_mach_export(task, port);
            if (error) return error;
        }
    }
    DarwinMachStatusReply reply = {
        .header = {.bits = 18u << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                   .local_port = local, .id = request.header.id + 100},
        .ndr = {[4] = 1}, .trailer_size = 8,
    };
    if (guest_copy_out(memory, address, &reply, sizeof(reply))) return DARWIN_KERN_INVALID_ADDRESS;
    uint32_t previous[3];
    memcpy(previous, state->registered_ports, sizeof(previous));
    memcpy(state->registered_ports, names, sizeof(names));
    for (size_t i = 0; i < 3; ++i) {
        DarwinPort *port = darwin_port(state, previous[i]);
        if (port) darwin_mach_forget_unreferenced(state, port);
    }
    return DARWIN_KERN_SUCCESS;
}

static int darwin_lookup_registered_ports(const GuestMemory *memory, DarwinAbiState *state, uint64_t address,
                                          uint32_t local, uint32_t sent, uint32_t capacity) {
    typedef struct {
        DarwinMachHeader header;
        uint32_t descriptors;
        DarwinMachPortDescriptor port[3];
        uint32_t trailer_type, trailer_size;
    } RegisteredPortsReply;
    if (sent != sizeof(DarwinMachHeader) || capacity < sizeof(RegisteredPortsReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    RegisteredPortsReply reply = {
        .header = {.bits = 0x80000000u | 18u << 8, .size = offsetof(RegisteredPortsReply, trailer_type),
                   .local_port = local, .id = 3504},
        .descriptors = 3, .trailer_size = 8,
    };
    DarwinPort *ports[3];
    for (size_t i = 0; i < 3; ++i) {
        uint32_t name = state->registered_ports[i];
        ports[i] = darwin_port(state, name);
        if (ports[i] && ports[i]->kind == DARWIN_PORT_REMOTE && kernel_channel_aborted(state->channels, ports[i]->channel))
            ports[i] = NULL;
        if (ports[i]) {
            // Each returned descriptor contributes one user reference, even for repeated names.
            uint32_t added = 1;
            for (size_t j = 0; j < i; ++j) added += ports[j] == ports[i];
            if (ports[i]->send_refs > UINT16_MAX - added) return DARWIN_KERN_NO_SPACE;
        }
        reply.port[i] = (DarwinMachPortDescriptor){.name = !name || ports[i] ? name : UINT32_MAX,
                                                   .disposition = MACH_MOVE_SEND};
    }
    if (guest_copy_out(memory, address, &reply, sizeof(reply))) return DARWIN_KERN_INVALID_ADDRESS;
    for (size_t i = 0; i < 3; ++i)
        if (ports[i]) ++ports[i]->send_refs;
    return DARWIN_KERN_SUCCESS;
}

static int darwin_task_identity_token_rpc(KernelTask *task, const DarwinPort *server, uint64_t address,
                                          uint32_t local, uint32_t id, uint32_t sent, uint32_t capacity) {
    const GuestMemory *memory = task->process->memory;
    DarwinAbiState *state = &task->process->darwin;
    uint32_t expected = id == 3457 ? sizeof(DarwinMachHeader) : sizeof(DarwinMachIntRequest);
    if (sent != expected || capacity < sizeof(DarwinMachPortReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    int32_t target_pid = server ? server->watch_pid : kernel_getpid(task);
    uint64_t identity = server ? server->watch_identity : 0;
    if (!identity) {
        KernelProcessTable *table = kernel_cred_table(task->process);
        KernelPidRecord rec;
        if (table && !kernel_ptable_darwin_pidinfo(table, task->process->pid, target_pid, 0, NULL, &rec))
            identity = rec.identity;
    }
    uint32_t kind = id == 3457 ? DARWIN_PORT_TASK_ID_TOKEN : DARWIN_PORT_TASK_NAME;
    DarwinPort *tp = darwin_task_send_right(state, kind, target_pid, identity);
    if (!tp) return DARWIN_KERN_NO_SPACE;
    int result = darwin_port_reply(memory, address, local, tp->name, id + 100);
    if (result) darwin_task_send_rollback(tp);
    return result;
}

static int darwin_task_special_port(KernelTask *task, uint64_t address,
                                    uint32_t local, uint32_t sent, uint32_t capacity) {
    const GuestMemory *memory = task->process->memory;
    DarwinAbiState *state = &task->process->darwin;
    if (sent != sizeof(DarwinMachIntRequest) || capacity < sizeof(DarwinMachPortReply))
        return DARWIN_KERN_INVALID_ARGUMENT;
    DarwinMachIntRequest request;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return DARWIN_KERN_INVALID_ADDRESS;
    if (request.value == DARWIN_TASK_DEBUG_CONTROL_PORT)
        return darwin_channel_reply(task, address, local, 3509, state->debug_control_channel);
    uint32_t channel;
    switch (request.value) {
    case DARWIN_TASK_BOOTSTRAP_PORT: {
        if (state->bootstrap.cleared) return darwin_port_reply(memory, address, local, DARWIN_MACH_PORT_NULL, 3509);
        channel = state->bootstrap.channel;
        if (!channel) channel = darwin_host_port_channel(task, DARWIN_HOST_LAUNCHCTL_PORT);
        // In 25A362 launchd publishes its root server in the coalition slot
        // during boot, before enabling the launchctl slot for the same port.
        KernelProcessTable *table = kernel_cred_table(task->process);
        if (!channel && table && table->records->darwin_sandbox_schema == DARWIN_SANDBOX_MACOS_25A362)
            channel = darwin_host_port_channel(task, DARWIN_HOST_COALITION_PORT);
        break;
    }
    case DARWIN_TASK_ACCESS_PORT:
        channel = state->task_access_channel;
        if (!channel) return darwin_port_reply(memory, address, local, DARWIN_MACH_PORT_NULL, 3509);
        break;
    default:
        return DARWIN_KERN_NOT_SUPPORTED;
    }
    if (channel) return darwin_channel_reply(task, address, local, 3509, channel);
    if (state->bootstrap_refs == UINT16_MAX) return DARWIN_KERN_NO_SPACE;
    int result = darwin_port_reply(memory, address, local, DARWIN_BOOTSTRAP, 3509);
    if (!result) ++state->bootstrap_refs;
    return result;
}

static int darwin_resolve_special_channel(KernelTask *task, uint32_t name, uint32_t *channel) {
    DarwinAbiState *state = &task->process->darwin;
    *channel = 0;
    if (name == DARWIN_MACH_PORT_NULL) return DARWIN_KERN_SUCCESS;
    DarwinPort *port = darwin_port(state, name);
    if (!port || !port->send_refs || (port->kind != DARWIN_PORT_RECEIVE && port->kind != DARWIN_PORT_REMOTE))
        return MACH_SEND_INVALID_RIGHT;
    if (port->kind == DARWIN_PORT_RECEIVE) {
        int error = darwin_mach_export(task, port);
        if (error) return error;
    } else if (kernel_channel_aborted(state->channels, port->channel)) {
        return MACH_SEND_INVALID_RIGHT;
    }
    *channel = port->channel;
    return DARWIN_KERN_SUCCESS;
}

static int darwin_set_host_special_port(KernelTask *task, uint64_t address,
                                       uint32_t local, uint32_t sent, uint32_t capacity) {
    struct {
        DarwinMachHeader header;
        uint32_t descriptors;
        DarwinMachPortDescriptor port;
        uint8_t ndr[8];
        int32_t which;
    } request;
    KernelProcess *process = task->process;
    const GuestMemory *memory = process->memory;
    if (sent != sizeof(request) || capacity < sizeof(DarwinMachStatusReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return DARWIN_KERN_INVALID_ADDRESS;
    if (!(request.header.bits & 0x80000000u) || request.descriptors != 1 ||
        request.port.type || request.port.disposition != MACH_COPY_SEND) return MACH_SEND_INVALID_RIGHT;
    if (request.which < DARWIN_HOST_FIRST_USER_PORT || request.which > DARWIN_HOST_LAST_USER_PORT)
        return DARWIN_KERN_INVALID_ARGUMENT;
    KernelProcessTable *table = kernel_cred_table(process);
    Instance *instance = process->instance;
    if (!instance || !instance->darwin_host_ports || !instance->channels) return DARWIN_KERN_NOT_SUPPORTED;
    if (kernel_task_cred(task)->euid ||
        kernel_ptable_darwin_sandbox_host_port(table, process->pid)) return DARWIN_KERN_NO_ACCESS;

    uint32_t channel;
    int result = darwin_resolve_special_channel(task, request.port.name, &channel);
    if (result) return result;
    if (channel && kernel_channel_reference(instance->channels, channel)) return MACH_SEND_INVALID_RIGHT;
    const DarwinMachStatusReply reply = {
        .header = {.bits = 18u << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                   .local_port = local, .id = 513},
        .ndr = {[4] = 1}, .trailer_size = 8,
    };
    uint32_t release = channel;
    if (guest_copy_out(memory, address, &reply, sizeof(reply))) result = DARWIN_KERN_INVALID_ADDRESS;
    else {
        release = atomic_exchange(&instance->darwin_host_ports->channels[request.which], channel);
        if (request.which == DARWIN_HOST_SYSPOLICY_PORT && channel && !release) {
            // Model XNU AppleSystemPolicy.kext early-boot upcall on HOST_SYSPOLICY_PORT (29)
            // so launchd activates syspolicyd before lsd holds LSDBExecutionContext write lock
            // while calling SecAssessmentTicketRegisterXPC -> com.apple.security.syspolicy.
            DarwinMachEnvelope ping = {
                .header = {.bits = MACH_MOVE_SEND << 8, .size = sizeof(DarwinMachHeader), .id = 0},
            };
            KernelChannelPart part = {.data = &ping, .length = sizeof(ping)};
            (void)kernel_channel_try_send(instance->channels, channel, &part, 1);
        }
    }
    if (release) kernel_channel_unreference(instance->channels, release);
    return result;
}

static int darwin_resolve_bootstrap(KernelTask *task, uint32_t name, DarwinBootstrapPort *bootstrap) {
    *bootstrap = (DarwinBootstrapPort){.cleared = name == DARWIN_MACH_PORT_NULL};
    if (name == DARWIN_BOOTSTRAP && task->process->darwin.bootstrap_refs) return DARWIN_KERN_SUCCESS;
    return darwin_resolve_special_channel(task, name, &bootstrap->channel);
}

static int darwin_set_special_port(KernelTask *task, uint64_t address, uint32_t local, uint32_t sent, uint32_t capacity) {
    const GuestMemory *memory = task->process->memory;
    DarwinAbiState *state = &task->process->darwin;
    struct {
        DarwinMachHeader header;
        uint32_t descriptors;
        DarwinMachPortDescriptor port;
        uint8_t ndr[8];
        int32_t which;
    } request;
    if (sent != sizeof(request) || capacity < sizeof(DarwinMachStatusReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return DARWIN_KERN_INVALID_ADDRESS;
    if (request.descriptors != 1 || request.port.type || request.port.disposition != MACH_COPY_SEND)
        return MACH_SEND_INVALID_RIGHT;
    DarwinBootstrapPort bootstrap = {0};
    uint32_t access = 0;
    int error = 0, status = DARWIN_KERN_SUCCESS;
    switch (request.which) {
    case DARWIN_TASK_BOOTSTRAP_PORT:
        error = darwin_resolve_bootstrap(task, request.port.name, &bootstrap);
        break;
    case DARWIN_TASK_DEBUG_CONTROL_PORT:
        error = darwin_resolve_special_channel(task, request.port.name, &access);
        break;
    case DARWIN_TASK_ACCESS_PORT:
        if (state->task_access_channel) status = DARWIN_KERN_NO_ACCESS;
        else error = darwin_resolve_special_channel(task, request.port.name, &access);
        break;
    default:
        state->unsupported_task_port = request.which;
        return DARWIN_KERN_NOT_SUPPORTED;
    }
    if (error) return error;
    DarwinMachStatusReply response = {
        .header = {.bits = 18u << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                   .local_port = local, .id = request.header.id + 100},
        .ndr = {[4] = 1}, .result = status, .trailer_size = 8,
    };
    if (guest_copy_out(memory, address, &response, sizeof(response))) return DARWIN_KERN_INVALID_ADDRESS;
    if (status == DARWIN_KERN_SUCCESS) {
        if (request.which == DARWIN_TASK_BOOTSTRAP_PORT) state->bootstrap = bootstrap;
        else if (request.which == DARWIN_TASK_ACCESS_PORT) state->task_access_channel = access;
        else if (state->debug_control_channel != access) {
            // Hold a guest send right independently of the caller's port name.
            if (access) kernel_channel_sender_add(state->channels, access);
            if (state->debug_control_channel)
                kernel_channel_sender_drop(state->channels, state->debug_control_channel);
            state->debug_control_channel = access;
        }
    }
    return DARWIN_KERN_SUCCESS;
}

static int darwin_activity_ids(KernelTask *task, const DarwinHost *darwin, const uint64_t args[8]) {
    DarwinAbiState *state = &task->process->darwin;
    if (args[0] != DARWIN_TASK_SELF) return DARWIN_MACH_SEND_INVALID_DEST;
    // The display server correlates transactions across clients. A process-local
    // counter would reuse the same serials on every independent guest launch.
    if (darwin_external_service_allowed(task) && darwin->service_activity_ids && args[1] && args[1] <= INT32_MAX) {
        uint64_t first;
        int error = darwin->service_activity_ids((int)args[1], &first);
        if (!error) return guest_copy_out(task->process->memory, args[2], &first, sizeof(first)) ?
                            DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
        if (error != DARWIN_KERN_NOT_SUPPORTED) return error;
    }
    if (!args[1] || args[1] > UINT32_MAX - state->last_activity_id) return DARWIN_KERN_INVALID_ARGUMENT;
    uint32_t version = darwin_process_version(kernel_cred_table(task->process), task->process->pid);
    uint64_t first = ((uint64_t)version << 32) | (state->last_activity_id + 1);
    if (guest_copy_out(task->process->memory, args[2], &first, sizeof(first))) return DARWIN_KERN_INVALID_ADDRESS;
    state->last_activity_id += (uint32_t)args[1];
    return DARWIN_KERN_SUCCESS;
}

static int darwin_task_info(KernelTask *task, const DarwinPort *target, uint64_t address, uint32_t local,
                            uint32_t sent, uint32_t capacity) {
    const GuestMemory *memory = task->process->memory;
    DarwinHostInfoRequest request;
    if (sent != sizeof(request) || capacity < sizeof(DarwinTaskAuditReply))
        return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return DARWIN_KERN_INVALID_ADDRESS;
    if (request.flavor != 15 || request.count < 8) return DARWIN_KERN_NOT_SUPPORTED; // TASK_AUDIT_TOKEN

    DarwinTaskAuditReply reply = {
        .header = {.bits = 18u << 8, .size = offsetof(DarwinTaskAuditReply, trailer_type),
                   .local_port = local, .id = 3505},
        .ndr = {[4] = 1}, .count = 8, .trailer_size = 8,
    };
    if (target && target->kind == DARWIN_PORT_TASK_NAME) {
        KernelProcessTable *table = kernel_cred_table(task->process);
        KernelPidRecord rec;
        if (!table || kernel_ptable_darwin_pidinfo(table, task->process->pid, target->watch_pid, 0, NULL, &rec) ||
            (target->watch_identity && rec.identity != target->watch_identity))
            return DARWIN_KERN_FAILURE;
        DarwinAuditInfo info = darwin_audit_info(task);
        reply.token[0] = info.uid;
        reply.token[1] = rec.cred.euid;
        reply.token[2] = rec.cred.egid;
        reply.token[3] = rec.cred.uid;
        reply.token[4] = rec.cred.gid;
        reply.token[5] = (uint32_t)target->watch_pid;
        reply.token[6] = (uint32_t)info.session;
        reply.token[7] = kernel_darwin_process_version(&rec);
    } else {
        darwin_audit_token(task, reply.token);
    }
    return guest_copy_out(memory, address, &reply, sizeof(reply)) ?
           DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
}

static int64_t darwin_proc_info(KernelTask *task, const uint64_t args[6]) {
    enum { LISTPIDS = 1, PIDINFO = 2, SETCONTROL = 5, DIRTYCONTROL = 8, SELFSET_THREADNAME = 2, THREAD_NAME_MAX = 64,
           BSD_INFO = 3, TASK_INFO = 4, VNODE_PATH_INFO = 9, PATH_INFO = 11, BSD_SHORT = 13, UNIQUE_ID = 17, BSD_UNIQUE = 18, COALITION_INFO = 20,
           PLATFORM_INFO = 30, LP64 = 0x10, INEXIT = 4, EXECED = 0x4000,
           RUNNING = 2, STOPPED = 4, ZOMBIE = 5 };
    KernelProcessTable *table = kernel_cred_table(task->process);
    int32_t pid = task->process->pid;
    if (args[0] == LISTPIDS) {
        unsigned type = (uint32_t)args[1];
        uint32_t filter = (uint32_t)args[2];
        if (type == KERNEL_DARWIN_PROC_UID || type == KERNEL_DARWIN_PROC_RUID)
            filter = kernel_cred_canonical_id(task, KERNEL_UID_MAP, filter);
        int32_t ids[KERNEL_PID_SLOTS];
        int count = kernel_ptable_darwin_listpids(table, pid, type, filter, args[4] ? ids : NULL,
                                                  (uint32_t)args[5] / sizeof(ids[0]));
        if (count < 0) return count;
        if (!args[4]) return (count + 20) * sizeof(ids[0]); // XNU's allowance for new processes
        if (!count) return 0;
        size_t size = (size_t)count * sizeof(ids[0]);
        int error = guest_copy_out(task->process->memory, args[4], ids, size);
        return error ? error : (int64_t)size;
    }
    if (args[0] == DIRTYCONTROL)
        return kernel_ptable_darwin_dirty(table, pid, (int32_t)args[1],
                                         kernel_task_cred(task), (uint32_t)args[2], (uint32_t)args[3]);
    if (args[0] == SETCONTROL && args[2] == SELFSET_THREADNAME) {
        if (args[1] != (uint64_t)kernel_getpid(task)) return -LINUX_EINVAL;
        int error = kernel_ptable_darwin_proc_access(table, pid, pid, DARWIN_SANDBOX_PROCESS_SETCONTROL);
        if (error) return error;
        char name[THREAD_NAME_MAX] = {0};
        uint32_t size = (uint32_t)args[5];
        if (size >= sizeof(name)) return -LINUX_ENAMETOOLONG;
        if (size && guest_copy_in(task->process->memory, args[4], name, size)) return -LINUX_EFAULT;
        kernel_task_set_comm(task, name);
        return 0;
    }
    if (args[0] != PIDINFO) return -LINUX_ENOSYS;
    if (args[2] == PATH_INFO) {
        if (args[5] < DARWIN_PATH_MAX) return -LINUX_ENOMEM;
        if (args[5] > 4 * DARWIN_PATH_MAX) return -LINUX_EOVERFLOW;
        if (!args[1] || args[1] > INT32_MAX) return -LINUX_ESRCH;
        char path[DARWIN_PATH_MAX] = {0};
        if (!table) return -LINUX_ESRCH;
        int error = kernel_ptable_darwin_pidpath(table, pid, (int32_t)args[1], path, sizeof(path));
        if (error) return error;
        return guest_copy_out(task->process->memory, args[4], path, strlen(path) + 1);
    }
    size_t size;
    switch (args[2]) {
    case BSD_INFO: size = sizeof(DarwinProcBsdInfo); break;
    case TASK_INFO: size = 96; break;
    case VNODE_PATH_INFO: size = 2352; break;
    case BSD_SHORT: size = sizeof(DarwinProcBsdShortInfo); break;
    case UNIQUE_ID: size = sizeof(DarwinProcUniqueInfo); break;
    case BSD_UNIQUE: size = sizeof(DarwinProcBsdUniqueInfo); break;
    case COALITION_INFO: size = sizeof(DarwinProcCoalitionInfo); break;
    case PLATFORM_INFO: size = sizeof(uint32_t); break;
    default: return -LINUX_ENOSYS;
    }
    if (args[5] < size) return -LINUX_ENOMEM;
    if (!args[1] || args[1] > INT32_MAX) return -LINUX_ESRCH;
    int32_t visible = (int32_t)args[1];
    const int self = visible == kernel_getpid(task);
    const KernelCredentials *caller = kernel_task_cred(task);
    KernelPidRecord record = {.id = visible, .state = KERNEL_PID_RUNNING, .cred = *caller};
    if (table) {
        const KernelCredentials *same_user = !self && (args[2] == BSD_INFO || args[2] == BSD_UNIQUE) ? caller : NULL;
        int include_zombie = args[2] != COALITION_INFO && args[3] != 0;
        int error = kernel_ptable_darwin_pidinfo(table, pid, visible, include_zombie, same_user, &record);
        if (error) return error;
    } else if (self) {
        record.identity = (uint32_t)task->process->pid;
        memcpy(record.darwin_executable_uuid, task->process->darwin.executable_uuid, sizeof(record.darwin_executable_uuid));
    } else {
        return -LINUX_ESRCH;
    }
    if (args[2] == PLATFORM_INFO) {
        if (!record.darwin_build_platform) return -LINUX_ENOSYS;
        int error = guest_copy_out(task->process->memory, args[4], &record.darwin_build_platform, size);
        return error ? error : (int64_t)size;
    }
    if (args[2] == TASK_INFO) {
        uint8_t zero[96] = {0};
        int error = guest_copy_out(task->process->memory, args[4], zero, sizeof(zero));
        return error ? error : (int64_t)sizeof(zero);
    }
    if (args[2] == VNODE_PATH_INFO) {
        uint8_t buf[2352] = {0};
        // pvi_cdir.vip_path at offset 152, pvi_rdir.vip_path at offset 1328
        buf[152] = '/';
        buf[1328] = '/';
        int error = guest_copy_out(task->process->memory, args[4], buf, sizeof(buf));
        return error ? error : (int64_t)sizeof(buf);
    }
    if (args[2] == COALITION_INFO) {
        DarwinProcCoalitionInfo info = {0};
        _Static_assert(sizeof(info.id) == sizeof(record.darwin_coalitions.id), "Darwin coalition types");
        memcpy(info.id, record.darwin_coalitions.id, sizeof(info.id));
        int error = guest_copy_out(task->process->memory, args[4], &info, size);
        return error ? error : (int64_t)size;
    }
    DarwinProcBsdUniqueInfo info = {.unique = {.identity = record.identity}};
    if (record.parent || visible != 1) info.unique.parent_identity = record.darwin_parent_identity;
    info.unique.version = (int32_t)kernel_darwin_process_version(&record);
    if (info.unique.parent_identity)
        info.unique.parent_version = (int32_t)(record.darwin_parent_version ? record.darwin_parent_version :
                                              kernel_darwin_pid_version(info.unique.parent_identity));
    memcpy(info.unique.executable_uuid, record.darwin_executable_uuid, sizeof(info.unique.executable_uuid));

    if (args[2] != UNIQUE_ID) {
        const KernelCredentials *cred = self ? caller : &record.cred;
        DarwinProcBsdInfo *bsd = &info.bsd;
        bsd->flags = LP64 | (record.exiting || record.state == KERNEL_PID_ZOMBIE ? INEXIT : 0);
        if (record.flags & KERNEL_PID_EXECED) bsd->flags |= EXECED;
        bsd->status = record.state == KERNEL_PID_STOPPED ? STOPPED : record.state == KERNEL_PID_ZOMBIE ? ZOMBIE : RUNNING;
        if (record.state == KERNEL_PID_ZOMBIE) bsd->exit_status = kernel_darwin_wait_status(record.status);
        bsd->pid = (uint32_t)record.id;
        bsd->parent_pid = (uint32_t)record.parent;
        bsd->uid = kernel_cred_guest_id(task, KERNEL_UID_MAP, cred->euid);
        bsd->gid = kernel_cred_guest_id(task, KERNEL_GID_MAP, cred->egid);
        bsd->real_uid = kernel_cred_guest_id(task, KERNEL_UID_MAP, cred->uid);
        bsd->real_gid = kernel_cred_guest_id(task, KERNEL_GID_MAP, cred->gid);
        bsd->saved_uid = kernel_cred_guest_id(task, KERNEL_UID_MAP, cred->suid);
        bsd->saved_gid = kernel_cred_guest_id(task, KERNEL_GID_MAP, cred->sgid);
        bsd->pgid = (uint32_t)record.pgid;
        if (args[2] == BSD_SHORT) {
            DarwinProcBsdShortInfo short_info = {
                .pid = bsd->pid, .parent_pid = bsd->parent_pid, .pgid = bsd->pgid, .status = bsd->status,
                .flags = bsd->flags, .uid = bsd->uid, .gid = bsd->gid, .real_uid = bsd->real_uid, .real_gid = bsd->real_gid,
                .saved_uid = bsd->saved_uid, .saved_gid = bsd->saved_gid,
            };
            memcpy(short_info.comm, record.comm, sizeof(short_info.comm));
            int error = guest_copy_out(task->process->memory, args[4], &short_info, sizeof(short_info));
            return error ? error : (int64_t)size;
        }
        bsd->terminal = UINT32_MAX;
        if (self)
            for (int fd = guest_fd_next((task->process->files ? task->process->files->table : NULL), 0); fd >= 0; fd = guest_fd_next((task->process->files ? task->process->files->table : NULL), fd + 1))
                ++bsd->open_files;
        memcpy(bsd->comm, record.comm, sizeof(bsd->comm));
        if (record.start_ns) {
            int64_t started = kernel_clock_realtime_ns() - (kernel_clock_monotonic_ns() - (int64_t)record.start_ns);
            if (started > 0) {
                bsd->start_seconds = (uint64_t)started / 1000000000;
                bsd->start_microseconds = (uint64_t)started % 1000000000 / 1000;
            }
        }
    }
    const void *data = args[2] == UNIQUE_ID ? (const void *)&info.unique : &info;
    int error = guest_copy_out(task->process->memory, args[4], data, size);
    return error ? error : (int64_t)size;
}

// Give the VMIA port table ownership of an external service send right. Guest references share it.
static DarwinPort *darwin_import_service(DarwinAbiState *state, const DarwinHost *darwin,
                                         uint32_t service_flags, uint32_t endpoint) {
    for (size_t i = 0; i < state->port_slots; ++i) {
        DarwinPort *port = darwin_port_at(state, i);
        if (port->kind != DARWIN_PORT_SERVICE || port->endpoint != endpoint || port->service_flags != service_flags)
            continue;
        darwin->service_release(endpoint);
        return port->send_refs < UINT16_MAX ? port : NULL;
    }
    uint32_t name = darwin_receive_port(state, 0, 0, 0);
    if (!name) {
        darwin->service_release(endpoint);
        return NULL;
    }
    DarwinPort *port = darwin_port(state, name);
    port->kind = DARWIN_PORT_SERVICE;
    port->service_flags = service_flags;
    port->endpoint = endpoint;
    return port;
}

static void darwin_finish_import(DarwinPort *port, const DarwinHost *darwin, int result) {
    if (!result) {
        ++port->send_refs;
    } else if (!port->send_refs) {
        darwin->service_release(port->endpoint);
        *port = (DarwinPort){0};
    }
}

// libxpc retries a short MACH_RCV_LARGE buffer with a receive-only call. Keep
// the inline error on the reply port so the retry can consume it exactly once.
static int darwin_bootstrap_error(KernelTask *task, const DarwinHost *darwin, uint64_t address,
                                  DarwinPort *reply, uint32_t capacity, uint32_t options, int status) {
    KernelProcessTable *table = kernel_cred_table(task->process);
    uint32_t pid = (uint32_t)kernel_getpid(task);
    uint32_t version = darwin_process_version(table, task->process->pid);
    unsigned char message[DARWIN_BOOTSTRAP_MESSAGE_MAX];
    darwin_bootstrap_lookup_reply(message, reply->name, reply->sequence, pid, version,
                                  DARWIN_MACH_PORT_NULL, status);
    DarwinMachHeader header;
    memcpy(&header, message, sizeof(header));
    size_t body = header.size - sizeof(header);
    DarwinMachPacket *packet = calloc(1, sizeof(*packet) + body);
    if (!packet) return DARWIN_KERN_NO_SPACE;
    packet->header = header;
    memcpy(packet->body, message + sizeof(header), body);
    memcpy(packet->audit, message + header.size + 5 * sizeof(uint32_t), sizeof(packet->audit));
    darwin_mach_enqueue(task, darwin, reply, packet);
    uint32_t size;
    return kernel_darwin_receive_message(task, darwin, reply, address, capacity, options, &size);
}

static int darwin_bootstrap_rpc(KernelTask *task, const DarwinHost *darwin, uint64_t address,
                               DarwinPort *reply, uint32_t sent, uint32_t capacity, uint32_t options) {
    const GuestMemory *memory = task->process->memory;
    DarwinAbiState *state = &task->process->darwin;
    unsigned char message[DARWIN_BOOTSTRAP_MESSAGE_MAX];
    if (sent > sizeof(message)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, address, message, sent)) return DARWIN_KERN_INVALID_ADDRESS;
    const char *name;
    uint32_t user;
    if (!darwin_bootstrap_request(message, sent, DARWIN_BOOTSTRAP, &name, &user))
        return darwin_bootstrap_error(task, darwin, address, reply, capacity, options,
                                      DARWIN_BOOTSTRAP_UNKNOWN_SERVICE);

    KernelProcessTable *table = kernel_cred_table(task->process);
    uint32_t pid = (uint32_t)kernel_getpid(task);
    DarwinMachHeader request;
    memcpy(&request, message, sizeof(request));
    int check_in = request.id == DARWIN_BOOTSTRAP_CHECK_IN;
    int decision = kernel_ptable_check_darwin_sandbox(table, task->process->pid, (int32_t)pid, -1,
                                                     check_in ? DARWIN_SANDBOX_MACH_REGISTER : DARWIN_SANDBOX_MACH_LOOKUP,
                                                     DARWIN_SANDBOX_NAME_GLOBAL, name, NULL);
    if (decision && decision != -LINUX_ENOSYS)
        return darwin_bootstrap_error(task, darwin, address, reply, capacity, options,
                                      DARWIN_BOOTSTRAP_NOT_PRIVILEGED);
    Instance *instance = task->process->instance;
    KernelChannels *channels = instance ? instance->channels : NULL;
    if (check_in) {
        if (!channels || !name[0]) return DARWIN_KERN_INVALID_ARGUMENT;
        uint32_t right = darwin_receive_port(state, 0, 5, 0);
        if (!right) return DARWIN_KERN_NO_SPACE;
        DarwinPort *port = darwin_port(state, right);
        int error = darwin_mach_export(task, port);
        if (!error) error = kernel_channel_bind(channels, port->channel, name);
        if (!error) {
            size_t size = darwin_bootstrap_check_in_reply(message, reply->name, reply->sequence, right);
            if (capacity < size) error = MACH_RECEIVE_TOO_LARGE;
            else if (guest_copy_out(memory, address, message, size)) error = MACH_RECEIVE_INVALID_DATA;
        }
        if (!error) {
            ++reply->sequence;
            return 0;
        }
        darwin_mach_clear(state, darwin, port);
        *port = (DarwinPort){0};
        if (error == -LINUX_EEXIST)
            return darwin_bootstrap_error(task, darwin, address, reply, capacity, options,
                                          DARWIN_BOOTSTRAP_SERVICE_ACTIVE);
        return error < 0 ? DARWIN_KERN_NO_SPACE : error;
    }
    uint32_t channel = channels && request.id == DARWIN_BOOTSTRAP_LOOKUP ? kernel_channel_lookup(channels, name) : 0;
    if (channel) {
        state->channels = channels;
        state->memory_instance = instance;
        uint32_t right = darwin_mach_import_send(state, channel);
        if (!right) return DARWIN_KERN_NO_SPACE;
        uint32_t version = darwin_process_version(table, task->process->pid);
        size_t size = darwin_bootstrap_lookup_reply(message, reply->name, reply->sequence, pid, version, right, 0);
        if (capacity < size || guest_copy_out(memory, address, message, size)) {
            DarwinPort *port = darwin_port(state, right);
            --port->send_refs;
            darwin_mach_forget_unreferenced(state, port);
            return capacity < size ? MACH_RECEIVE_TOO_LARGE : MACH_RECEIVE_INVALID_DATA;
        }
        ++reply->sequence;
        return 0;
    }
    uint32_t endpoint = 0, service_flags = 0;
    int status = DARWIN_BOOTSTRAP_UNKNOWN_SERVICE;
    if (darwin_external_service_allowed(task) && darwin->service_lookup && darwin->service_release)
        status = darwin->service_lookup(name, user, &endpoint, &service_flags);
    if (status) return darwin_bootstrap_error(task, darwin, address, reply, capacity, options, status);
    DarwinPort *port = darwin_import_service(state, darwin, service_flags, endpoint);
    if (!port) return DARWIN_KERN_NO_SPACE;
    uint32_t version = darwin_process_version(table, task->process->pid);
    size_t size = darwin_bootstrap_lookup_reply(message, reply->name, reply->sequence, pid, version,
                                               port->name, 0);
    int result = capacity < size ? 0x10004004 : // MACH_RCV_TOO_LARGE
                 guest_copy_out(memory, address, message, size) ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
    if (!result) ++reply->sequence;
    darwin_finish_import(port, darwin, result);
    return result;
}

static int darwin_clock_time_rpc(const GuestMemory *memory, uint64_t address, uint32_t clock,
                                 uint32_t local, uint32_t sent, uint32_t capacity) {
    if (sent != sizeof(DarwinMachHeader) || capacity < sizeof(DarwinClockTimeReply))
        return DARWIN_KERN_INVALID_ARGUMENT;
    int64_t now = clock == DARWIN_SYSTEM_CLOCK ? kernel_clock_monotonic_ns() : kernel_clock_realtime_ns();
    if (now < 0 || now / 1000000000 > UINT32_MAX) return DARWIN_KERN_NOT_SUPPORTED;
    DarwinClockTimeReply reply = {
        .header = {.bits = 18u << 8, .size = offsetof(DarwinClockTimeReply, trailer_type),
                   .local_port = local, .id = 1100},
        .ndr = {[4] = 1}, .seconds = (uint32_t)(now / 1000000000),
        .nanoseconds = (int32_t)(now % 1000000000), .trailer_size = 8,
    };
    return guest_copy_out(memory, address, &reply, sizeof(reply)) ?
           DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
}

uint64_t kernel_darwin_recover_pc(KernelTask *task, uint64_t pc) {
    if (!__atomic_exchange_n(&task->darwin.restart_pending, 0, __ATOMIC_ACQ_REL)) return pc;
    const DarwinAbiState *state = &task->process->darwin;
    uint32_t count = __atomic_load_n(&state->restartable_count, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < count; ++i) {
        DarwinRestartableRange range = state->restartable[i];
        if (pc > range.location && pc < range.location + range.length)
            return range.location + range.recovery_offset;
    }
    return pc;
}

static int darwin_restartable_sync(KernelTask *task, const DarwinHost *darwin) {
    KernelProcess *process = task->process;
    DarwinAbiState *state = &process->darwin;
    kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
    if (!state->restartable_count || (process->tasks == task && !task->next_task)) {
        kernel_lock_release(task);
        return DARWIN_KERN_SUCCESS;
    }
    if (!darwin->thread_rendezvous) {
        kernel_lock_release(task);
        return DARWIN_KERN_NOT_SUPPORTED;
    }
    if (state->restartable_sync) {
        kernel_lock_release(task);
        return DARWIN_KERN_ALREADY_WAITING;
    }
    state->restartable_sync = 1;
    for (KernelTask *thread = process->tasks; thread; thread = thread->next_task)
        if (thread != task) __atomic_store_n(&thread->darwin.restart_pending, 1, __ATOMIC_RELEASE);
    kernel_lock_release(task);

    int result = darwin->thread_rendezvous(task);

    kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
    if (result != DARWIN_KERN_SUCCESS) {
        for (KernelTask *thread = process->tasks; thread; thread = thread->next_task)
            if (thread != task) __atomic_store_n(&thread->darwin.restart_pending, 0, __ATOMIC_RELEASE);
    }
    state->restartable_sync = 0;
    kernel_lock_release(task);
    return result;
}

static int darwin_restartable_rpc(KernelTask *task, const DarwinHost *darwin, uint64_t address, uint32_t local, uint32_t id,
                                  uint32_t sent, uint32_t capacity) {
    const KernelProcess *process = task->process;
    DarwinAbiState *state = &task->process->darwin;
    if (capacity < sizeof(DarwinMachStatusReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    DarwinRestartableRange ranges[sizeof(state->restartable) / sizeof(state->restartable[0])];
    uint32_t count = 0;
    if (id == 8000) {
        kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
        int single_and_empty = (process->tasks == task && !task->next_task) && !state->restartable_count;
        kernel_lock_release(task);
        if (!single_and_empty) return DARWIN_KERN_NOT_SUPPORTED;
        if (sent < sizeof(DarwinRestartableRequest)) return DARWIN_KERN_INVALID_ARGUMENT;
        DarwinRestartableRequest request;
        if (guest_copy_in(process->memory, address, &request, sizeof(request)))
            return DARWIN_KERN_INVALID_ADDRESS;
        count = request.count;
        if (!count || count > sizeof(ranges) / sizeof(ranges[0]) ||
            sent != sizeof(request) + count * sizeof(ranges[0]))
            return DARWIN_KERN_INVALID_ARGUMENT;
        if (guest_copy_in(process->memory, address + sizeof(request), ranges, count * sizeof(ranges[0])))
            return DARWIN_KERN_INVALID_ADDRESS;
        for (uint32_t i = 0; i < count; ++i) {
            DarwinRestartableRange range = ranges[i];
            if (range.flags || range.length > 4096 || range.recovery_offset > 4096 ||
                ((range.location | range.recovery_offset) & 3) ||
                !guest_user_range((GuestAddress){range.location}, 4097))
                return DARWIN_KERN_INVALID_ARGUMENT;
            for (uint32_t j = 0; j < i; ++j)
                if (range.location < ranges[j].location + ranges[j].length &&
                    ranges[j].location < range.location + range.length)
                    return DARWIN_KERN_INVALID_ARGUMENT;
        }
    } else if (sent != sizeof(DarwinMachHeader)) {
        return DARWIN_KERN_INVALID_ARGUMENT;
    }
    DarwinMachStatusReply reply = {
        .header = {.bits = 18u << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                   .local_port = local, .id = (int32_t)id + 100},
        .ndr = {[4] = 1}, .trailer_size = 8,
    };
    if (id == 8001) reply.result = darwin_restartable_sync(task, darwin);
    if (count) {
        kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
        if (process->tasks != task || task->next_task || state->restartable_count) {
            kernel_lock_release(task);
            return DARWIN_KERN_NOT_SUPPORTED;
        }
        memcpy(state->restartable, ranges, count * sizeof(ranges[0]));
        __atomic_store_n(&state->restartable_count, count, __ATOMIC_RELEASE);
        kernel_lock_release(task);
    }
    if (guest_copy_out(process->memory, address, &reply, sizeof(reply)))
        return DARWIN_KERN_INVALID_ADDRESS;
    return DARWIN_KERN_SUCCESS;
}

static int64_t darwin_mach_unmap(KernelTask *task, uint64_t start, uint64_t size);

#pragma pack(push, 4)
typedef struct {
    DarwinMachHeader header;
    uint32_t descriptors;
    DarwinMachPortDescriptor entry;
    uint8_t ndr[8];
    uint64_t address, size, mask;
    uint32_t flags;
    uint64_t offset;
    uint32_t copy, protection, maximum, inheritance;
} DarwinMemoryEntryRequest;

typedef struct {
    DarwinMachHeader header;
    uint32_t descriptors;
    DarwinMachPortDescriptor task;
    uint8_t ndr[8];
    uint64_t target, size, mask;
    uint32_t flags;
    uint64_t source;
    uint32_t copy, inheritance;
} DarwinRemapRequest;

typedef struct {
    DarwinMachHeader header;
    uint8_t ndr[8];
    int32_t result;
    uint64_t address;
    uint32_t protection, maximum, trailer_type, trailer_size;
} DarwinRemapReply;

typedef struct {
    DarwinMachHeader header;
    uint8_t ndr[8];
    int32_t result;
    uint64_t address;
    uint32_t trailer_type, trailer_size;
} DarwinMemoryEntryReply;

typedef struct {
    DarwinMachHeader header;
    uint32_t descriptors;
    DarwinMachPortDescriptor parent;
    uint8_t ndr[8];
    uint64_t size, address;
    uint32_t permission;
} DarwinMakeEntryRequest;

typedef struct {
    DarwinMachHeader header;
    uint32_t descriptors;
    DarwinMachPortDescriptor entry;
    uint8_t ndr[8];
    uint64_t size;
    uint32_t trailer_type, trailer_size;
} DarwinMakeEntryReply;
#pragma pack(pop)

_Static_assert(sizeof(DarwinMemoryEntryRequest) == 100, "Darwin mach_vm_map request");
_Static_assert(sizeof(DarwinMemoryEntryReply) == 52, "Darwin mach_vm_map reply");
_Static_assert(sizeof(DarwinRemapRequest) == 92, "Darwin mach_vm_remap request");
_Static_assert(sizeof(DarwinRemapReply) == 60, "Darwin mach_vm_remap reply");
_Static_assert(sizeof(DarwinMakeEntryRequest) == 68, "Darwin mach_make_memory_entry_64 request");
_Static_assert(sizeof(DarwinMakeEntryReply) == 64, "Darwin mach_make_memory_entry_64 reply");

enum { VM_INHERIT_COPY = 1, VM_INHERIT_NONE = 2, LINUX_MADV_DONTFORK = 10 };

static int darwin_vm_status(const GuestMemory *memory, uint64_t address, DarwinMachHeader header, int status) {
    header.size = offsetof(DarwinMachStatusReply, trailer_type);
    DarwinMachStatusReply reply = {.header = header, .ndr = {[4] = 1}, .result = status, .trailer_size = 8};
    return guest_copy_out(memory, address, &reply, sizeof(reply)) ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
}

static int darwin_vm_no_inherit(KernelTask *task, uint64_t address, uint64_t size,
                               unsigned restrictions) {
    GuestSyscall advice = {.number = 233, .args = {address, size, LINUX_MADV_DONTFORK}};
    if (kernel_darwin_linux_syscall(task, &advice).value) return DARWIN_KERN_NOT_SUPPORTED;
    // The syscall dropped its MM lock before returning. Mach's ABI lock does
    // not serialize region replacement against a sibling's BSD mmap/munmap.
    unsigned held = kernel_lock_widen(task, KSYS_LOCK_MM_WRITE);
    int error = mm_record_restrict(task->process->memory, address, size, GUEST_DONTFORK | restrictions);
    kernel_lock_narrow(task, held);
    return error ? DARWIN_KERN_NO_SPACE : DARWIN_KERN_SUCCESS;
}

static int64_t darwin_map_shareable(KernelTask *task, const DarwinHost *darwin, uint64_t size) {
    Instance *instance = task->process->instance;
    kernel_instance_reap_darwin_backings(instance);
    int64_t handle;
    if (host_memory_create(size, &handle)) return -LINUX_ENOMEM;
    void *view = host_memory_map(handle, size);
    int error = view ? host_memory_grow(handle, view, 0, size) : -LINUX_ENOMEM;
    host_memory_unmap(view, size);
    MmSource source = {.host_file = handle, .writable = 1};
    KernelObjectId object = {0};
    if (!error) error = kernel_instance_register_darwin_backing(instance, KERNEL_OBJECT_DARWIN_MEMORY, handle,
                                                               size, &source.object, &object);
    int64_t address = error ? error : darwin->map_shared_object(&source, 0, size, DARWIN_PROT_DEFAULT);
    host_memory_close(handle);
    if (address < 0) {
        kernel_objects_unlisted(task->process->memory, object);
        kernel_instance_reap_darwin_backings(instance);
    }
    return address;
}

static int darwin_map_anonymous(KernelTask *task, const DarwinHost *darwin,
                                const DarwinMemoryEntryRequest *request, DarwinMemoryEntryReply *reply) {
    GuestMemory *memory = task->process->memory;
    const uint64_t mask = memory->page_size - 1;
    const uint32_t flags = request->flags & ~(uint32_t)(DARWIN_VM_ALIAS_MASK | DARWIN_VM_FLAGS_MTE);
    const int anywhere_flags = flags == DARWIN_VM_FLAGS_ANYWHERE ||
                               flags == (DARWIN_VM_FLAGS_ANYWHERE | DARWIN_VM_FLAGS_PURGABLE);
    const int no_inherit_rw = anywhere_flags &&
        request->protection == DARWIN_PROT_DEFAULT &&
        (request->maximum == DARWIN_PROT_DEFAULT || request->maximum == DARWIN_PROT_ALL) &&
        request->inheritance == VM_INHERIT_NONE;
    const int valid_prot = !(request->protection & ~DARWIN_PROT_DEFAULT) &&
        !(request->maximum & ~DARWIN_PROT_ALL) && (request->protection & ~request->maximum) == 0;
    const int copy_anywhere = anywhere_flags && valid_prot && request->maximum &&
        request->inheritance == VM_INHERIT_COPY;
    const int overwrite = (flags == DARWIN_VM_FLAGS_OVERWRITE ||
                           flags == (DARWIN_VM_FLAGS_OVERWRITE | DARWIN_VM_FLAGS_PURGABLE)) &&
        valid_prot &&
        (request->inheritance == VM_INHERIT_COPY || request->inheritance == VM_INHERIT_NONE);
    const int guard = (!flags || flags == DARWIN_VM_FLAGS_ANYWHERE) && !request->protection &&
        !request->maximum && request->inheritance == VM_INHERIT_COPY;
    if ((request->mask & ~mask) || request->offset || request->copy ||
        (!guard && !no_inherit_rw && !copy_anywhere && !overwrite))
        return DARWIN_KERN_NOT_SUPPORTED;
    if (!request->size || request->size > INT64_MAX - mask) return DARWIN_KERN_INVALID_ARGUMENT;
    const uint64_t size = (request->size + mask) & ~mask;
    if (overwrite || copy_anywhere) {
        if (overwrite && (!request->address || (request->address & mask) ||
                          !guest_user_range((GuestAddress){request->address}, size)))
            return DARWIN_KERN_INVALID_ADDRESS;
        uint64_t map_addr = overwrite ? request->address : 0;
        uint64_t map_flags = 2 | LINUX_MAP_ANONYMOUS | (overwrite ? DARWIN_MAP_FIXED : 0);
        GuestSyscall map = {.number = 222, .args = {map_addr, size, request->protection,
                                    map_flags, UINT64_MAX, 0}};
        int64_t mapped = kernel_darwin_linux_syscall(task, &map).value;
        if (mapped < 0) return DARWIN_KERN_NO_SPACE;
        unsigned restrictions = (request->maximum & 4u) ? 0 : GUEST_NO_EXEC;
        if (!request->maximum) restrictions |= GUEST_NO_ACCESS;
        if (request->inheritance == VM_INHERIT_NONE) {
            int result = darwin_vm_no_inherit(task, (uint64_t)mapped, size, restrictions);
            if (result) {
                darwin_mach_unmap(task, (uint64_t)mapped, size);
                return result;
            }
        }
        reply->address = (uint64_t)mapped;
        return DARWIN_KERN_SUCCESS;
    }
    if (no_inherit_rw) {
        // Fresh anonymous non-inherited RW mappings use a shareable backing so a named entry
        // can expose the same pages later, with independent receive-side protection.
        Instance *instance = task->process->instance;
        int64_t mapped;
        if (memory->objects && instance && instance->hold_handle && instance->release_handle &&
            darwin->map_shared_object) {
            mapped = darwin_map_shareable(task, darwin, size);
        } else {
            GuestSyscall map = {.number = 222, .args = {request->address, size, request->protection,
                                        2 | LINUX_MAP_ANONYMOUS, UINT64_MAX, 0}};
            mapped = kernel_darwin_linux_syscall(task, &map).value;
        }
        if (mapped < 0) return DARWIN_KERN_NO_SPACE;
        unsigned restrictions = request->maximum == DARWIN_PROT_DEFAULT ? GUEST_NO_EXEC : 0;
        int result = darwin_vm_no_inherit(task, (uint64_t)mapped, size, restrictions);
        if (result) darwin_mach_unmap(task, (uint64_t)mapped, size);
        else reply->address = (uint64_t)mapped;
        kernel_instance_reap_darwin_backings(instance);
        return result;
    }
    if (!flags && (!request->address || (request->address & mask) ||
                   !guest_user_range((GuestAddress){request->address}, size)))
        return DARWIN_KERN_INVALID_ADDRESS;
    uint64_t address = request->address;
    const int exact = !flags && !memory->window && darwin->reserve_guard_at && darwin->release_guard_at;
    if (exact) {
        kernel_lock_acquire(task, KSYS_LOCK_MM_WRITE);
        int result = mm_range_free(memory, address, size) ? darwin->reserve_guard_at(memory, address, size)
                                                          : DARWIN_KERN_NO_SPACE;
        if (result) {
            kernel_lock_release(task);
            return result;
        }
    } else {
        if (!flags) {
            kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
            int available = mm_range_free(memory, address, size);
            kernel_lock_release(task);
            if (!available) return DARWIN_KERN_NO_SPACE;
        }
        // With a hint, a host can return a different address without replacing any mapping.
        uint64_t map_flags = 2 | LINUX_MAP_ANONYMOUS | (!flags && memory->window ? DARWIN_MAP_FIXED : 0);
        GuestSyscall map = {.number = 222, .args = {address, size, 0, map_flags, UINT64_MAX, 0}};
        int64_t mapped = kernel_darwin_linux_syscall(task, &map).value;
        if (mapped < 0) return DARWIN_KERN_NO_SPACE;
        if (!flags && (uint64_t)mapped != address) {
            darwin_mach_unmap(task, (uint64_t)mapped, size);
            return DARWIN_KERN_NO_SPACE;
        }
        address = (uint64_t)mapped;
        kernel_lock_acquire(task, KSYS_LOCK_MM_WRITE);
    }
    int error = mm_record_map(memory, address, size, GUEST_ANONYMOUS | GUEST_NO_ACCESS);
    if (error && exact) darwin->release_guard_at(memory, address, size);
    kernel_lock_release(task);
    if (error) {
        if (!exact) darwin_mach_unmap(task, address, size);
        return DARWIN_KERN_NO_SPACE;
    }
    reply->address = address;
    return DARWIN_KERN_SUCCESS;
}

static int darwin_map_named(KernelTask *task, const DarwinHost *darwin,
                            const DarwinPort *port, const DarwinMemoryEntryRequest *request, uint64_t *address) {
    enum { VM_PROT_READ = 1, VM_PROT_WRITE = 2, VM_PROT_IS_MASK = 0x40, VM_INHERIT_SHARE = 0, VM_INHERIT_COPY = 1,
           VM_FLAGS_RETURN_DATA_ADDR = 0x100000 };
    const uint64_t mask = task->process->memory->page_size - 1;
    uint32_t prot = request->protection & ~(uint32_t)VM_PROT_IS_MASK;
    uint32_t max_prot = request->maximum & ~(uint32_t)VM_PROT_IS_MASK;
    if ((prot | max_prot) & ~(VM_PROT_READ | VM_PROT_WRITE)) return DARWIN_KERN_INVALID_RIGHT;
    if (prot & ~max_prot) return DARWIN_KERN_PROTECTION_FAILURE;
    if ((request->mask & ~mask) ||
        (request->inheritance != VM_INHERIT_NONE && request->inheritance != VM_INHERIT_SHARE &&
         request->inheritance != VM_INHERIT_COPY) ||
        (request->flags & ~((uint32_t)DARWIN_VM_ALIAS_MASK | VM_FLAGS_RETURN_DATA_ADDR)) != DARWIN_VM_FLAGS_ANYWHERE)
        return DARWIN_KERN_NOT_SUPPORTED;
    if (!request->size || request->size > UINT64_MAX - mask || (request->offset & mask)) return DARWIN_KERN_INVALID_ARGUMENT;
    uint64_t size = (request->size + mask) & ~mask;
    Instance *instance = task->process->instance;
    KernelObjectKey key;
    if (!instance || !instance->fetch_handle || !darwin || !darwin->map_shared_object ||
        kernel_object_key(instance->objects, port->object, &key) || key.kind != KERNEL_OBJECT_DARWIN_MEMORY)
        return DARWIN_KERN_INVALID_RIGHT;
    uint64_t backing_size = key.key[1] & ~(uint64_t)1;
    int entry_ro = (key.key[1] & 1ULL) != 0;
    int is_mask = ((request->protection | request->maximum) & VM_PROT_IS_MASK) != 0;
    if (request->offset > backing_size || size > backing_size - request->offset) return DARWIN_KERN_INVALID_ARGUMENT;
    if (entry_ro) {
        if (!is_mask && (prot & VM_PROT_WRITE)) return DARWIN_KERN_INVALID_RIGHT;
        prot &= ~(uint32_t)VM_PROT_WRITE;
        max_prot &= ~(uint32_t)VM_PROT_WRITE;
    }
    int want_write = !entry_ro && (max_prot & VM_PROT_WRITE) != 0;
    int64_t handle;
    if (instance->fetch_handle(instance, (int64_t)key.key[0], 0, &handle)) return DARWIN_KERN_INVALID_RIGHT;
    int64_t mapped = -1;
    if (request->copy) {
        GuestSyscall call = {.number = 222, .args = {0, size, 3, 2 | LINUX_MAP_ANONYMOUS, UINT64_MAX, 0}};
        mapped = kernel_darwin_linux_syscall(task, &call).value;
        if (mapped >= 0) {
            void *view = host_memory_map(handle, request->offset + size);
            int cerr = !view || guest_copy_out(task->process->memory, (uint64_t)mapped,
                                               (const uint8_t *)view + request->offset, size);
            if (view) host_memory_unmap(view, request->offset + size);
            if (!cerr && prot != 3) {
                GuestSyscall mprot = {.number = 226, .args = {(uint64_t)mapped, size, prot}};
                if (kernel_darwin_linux_syscall(task, &mprot).value < 0) cerr = 1;
            }
            if (cerr) {
                darwin_mach_unmap(task, (uint64_t)mapped, size);
                mapped = -1;
            }
        }
    } else {
        const MmSource source = {.host_file = handle, .writable = (unsigned)want_write,
                                 .shared_no_write = !want_write, .object = key};
        mapped = darwin->map_shared_object(&source, request->offset, size, prot);
    }
    host_memory_close(handle);
    if (mapped < 0) return DARWIN_KERN_NO_SPACE;
    unsigned restrictions = GUEST_NO_EXEC | (max_prot ? 0 : GUEST_NO_ACCESS);
    int result = request->inheritance == VM_INHERIT_NONE ?
                 darwin_vm_no_inherit(task, (uint64_t)mapped, size, restrictions) : 0;
    if (result) darwin_mach_unmap(task, (uint64_t)mapped, size);
    else *address = (uint64_t)mapped;
    return result;
}

typedef struct {
    const DarwinHost *host;
    GuestMemory *memory;
    uint64_t destination, source, size;
} DarwinSharedEntryMapping;

static int darwin_remap_entry_backing(void *context) {
    const DarwinSharedEntryMapping *mapping = context;
    uint32_t maximum;
    return mapping->host->remap_shared(mapping->memory, mapping->destination, mapping->source,
                                       mapping->size, &maximum);
}

static int darwin_make_entry_locked(KernelTask *task, const DarwinHost *darwin,
                                    uint64_t request_address, uint64_t response_address, uint32_t local,
                                    uint32_t sent, uint32_t capacity, DarwinSharedEntryMapping *mapping) {
    enum {
        VM_PROT_READ = 1, VM_PROT_WRITE = 2, VM_PROT_COPY = 0x10, VM_PROT_IS_MASK = 0x40,
        MAP_MEM_NAMED_CREATE = 0x020000, MAP_MEM_PURGABLE = 0x040000,
        MAP_MEM_USE_DATA_ADDR = 0x100000, MAP_MEM_VM_COPY = 0x200000, MAP_MEM_VM_SHARE = 0x400000,
        MAP_MEM_LEDGER_TAGGED = 0x002000,
    };
    GuestMemory *memory = task->process->memory;
    DarwinMakeEntryRequest request;
    if (sent != sizeof(request) || capacity < sizeof(DarwinMakeEntryReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, request_address, &request, sizeof(request)) ||
        guest_memory_prefix(memory, (GuestAddress){response_address}, sizeof(DarwinMakeEntryReply), GUEST_WRITE) !=
            sizeof(DarwinMakeEntryReply)) return DARWIN_KERN_INVALID_ADDRESS;
    if (request.descriptors != 1 || request.parent.type || request.parent.disposition != MACH_COPY_SEND)
        return MACH_SEND_INVALID_RIGHT;
    DarwinMachHeader header = {.bits = MACH_MOVE_SEND_ONCE << 8, .local_port = local, .id = request.header.id + 100};
    const uint32_t allowed_perm = VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY | VM_PROT_IS_MASK |
                                  MAP_MEM_NAMED_CREATE | MAP_MEM_PURGABLE |
                                  MAP_MEM_USE_DATA_ADDR | MAP_MEM_VM_COPY | MAP_MEM_VM_SHARE | MAP_MEM_LEDGER_TAGGED;
    if (request.parent.name || (request.permission & ~allowed_perm)) {
        if (darwin && darwin->diag_log)
            darwin->diag_log("make_entry_unsup", request.permission, request.parent.name, (int64_t)request.size);
        return darwin_vm_status(memory, response_address, header, DARWIN_KERN_NOT_SUPPORTED);
    }
    const uint64_t mask = memory->page_size - 1;
    Instance *instance = task->process->instance;
    if (!instance || !request.size || request.size > UINT64_MAX - mask)
        return darwin_vm_status(memory, response_address, header, DARWIN_KERN_INVALID_ARGUMENT);
    uint64_t page_offset = (request.permission & MAP_MEM_USE_DATA_ADDR) ? (request.address & mask) : 0;
    uint64_t base_address = request.address - page_offset;
    uint64_t aligned_size = (page_offset + request.size + mask) & ~mask;
    uint64_t ro_bit = (request.permission & VM_PROT_WRITE) ? 0ULL : 1ULL;
    KernelObjectId entry_object = {0};
    int drop_created = 0;
    if (request.permission & MAP_MEM_NAMED_CREATE) {
        int64_t handle = -1;
        if (host_memory_create(aligned_size, &handle))
            return darwin_vm_status(memory, response_address, header, DARWIN_KERN_NO_SPACE);
        void *view = host_memory_map(handle, aligned_size);
        int err = view ? host_memory_grow(handle, view, 0, aligned_size) : -LINUX_ENOMEM;
        if (view) host_memory_unmap(view, aligned_size);
        KernelObjectKey source_obj;
        if (!err) err = kernel_instance_register_darwin_backing(instance, KERNEL_OBJECT_DARWIN_MEMORY, handle,
                                                                aligned_size | ro_bit, &source_obj, &entry_object);
        host_memory_close(handle);
        if (err) {
            if (kernel_object_valid(entry_object)) kernel_object_put(instance->objects, entry_object);
            return darwin_vm_status(memory, response_address, header, DARWIN_KERN_NO_SPACE);
        }
        drop_created = 1;
    } else {
        size_t index;
        if ((base_address & mask) || !mm_find_region(memory, base_address, &index))
            return darwin_vm_status(memory, response_address, header, DARWIN_KERN_INVALID_ADDRESS);
        const GuestRegion *region = guest_region_at(memory, index);
        KernelObjectKey key;
        if (memory->objects && !kernel_object_key(memory->objects, region->object, &key) &&
            key.kind == KERNEL_OBJECT_DARWIN_MEMORY && base_address == region->start.value &&
            aligned_size <= (key.key[1] & ~(uint64_t)1) && !region->offset && region->size >= aligned_size &&
            (region->permissions & GUEST_READ)) {
            if (ro_bit && !(key.key[1] & 1ULL) && instance->fetch_handle) {
                int64_t handle = -1;
                KernelObjectKey ro_key;
                int err = instance->fetch_handle(instance, (int64_t)key.key[0], 0, &handle);
                if (!err) {
                    err = kernel_instance_register_darwin_backing(instance, KERNEL_OBJECT_DARWIN_MEMORY, handle,
                                                                  (key.key[1] & ~(uint64_t)1) | 1ULL, &ro_key,
                                                                  &entry_object);
                    host_memory_close(handle);
                }
                if (err) {
                    if (kernel_object_valid(entry_object)) kernel_object_put(instance->objects, entry_object);
                    return darwin_vm_status(memory, response_address, header, DARWIN_KERN_NO_SPACE);
                }
                drop_created = 1;
            } else {
                entry_object = region->object;
            }
        } else if (region->permissions & GUEST_READ) {
            int64_t handle = -1;
            if (host_memory_create(aligned_size, &handle))
                return darwin_vm_status(memory, response_address, header, DARWIN_KERN_NO_SPACE);
            void *view = host_memory_map(handle, aligned_size);
            int err = view ? host_memory_grow(handle, view, 0, aligned_size) : -LINUX_ENOMEM;
            if (!err && guest_copy_in(memory, base_address, view, aligned_size)) err = -LINUX_EFAULT;
            if (view) host_memory_unmap(view, aligned_size);
            KernelObjectKey source_obj;
            if (!err) err = kernel_instance_register_darwin_backing(instance, KERNEL_OBJECT_DARWIN_MEMORY, handle,
                                                                    aligned_size | ro_bit, &source_obj, &entry_object);
            int mapped_in_process = 0;
            if (!err && !(request.permission & MAP_MEM_VM_COPY) && !(region->permissions & GUEST_SHARED) &&
                darwin && darwin->map_shared_object && darwin->remap_shared &&
                base_address >= region->start.value &&
                aligned_size <= region->size - (base_address - region->start.value)) {
                // A live entry and its original address must see writes to the same pages.
                unsigned permissions = region->permissions;
                const MmSource src = {.host_file = handle, .writable = 1, .object = source_obj};
                int64_t tmp = darwin->map_shared_object(&src, 0, aligned_size, mm_linux_prot_from_perms(permissions));
                if (tmp >= 0) {
                    *mapping = (DarwinSharedEntryMapping){darwin, memory, base_address, (uint64_t)tmp, aligned_size};
                    err = mm_replace_shared_object(memory, base_address, aligned_size, permissions, entry_object,
                                                   darwin_remap_entry_backing, mapping);
                    if (!err) mapped_in_process = 1;
                } else {
                    err = (int)tmp;
                }
            }
            host_memory_close(handle);
            if (err) {
                if (kernel_object_valid(entry_object)) kernel_object_put(instance->objects, entry_object);
                return darwin_vm_status(memory, response_address, header, DARWIN_KERN_NO_SPACE);
            }
            drop_created = !mapped_in_process;
        } else {
            return darwin_vm_status(memory, response_address, header, DARWIN_KERN_INVALID_RIGHT);
        }
    }
    DarwinAbiState *state = &task->process->darwin;
    uint32_t name = darwin_import_object_port(state, instance, entry_object);
    if (drop_created) kernel_object_put(instance->objects, entry_object);
    if (!name) return darwin_vm_status(memory, response_address, header, DARWIN_KERN_NO_SPACE);
    header.bits |= 0x80000000u;
    header.size = offsetof(DarwinMakeEntryReply, trailer_type);
    DarwinMakeEntryReply reply = {
        .header = header, .descriptors = 1, .entry = {.name = name, .disposition = MACH_MOVE_SEND},
        .ndr = {[4] = 1}, .size = aligned_size, .trailer_size = 8,
    };
    if (!guest_copy_out(memory, response_address, &reply, sizeof(reply))) return DARWIN_KERN_SUCCESS;
    DarwinPort *port = darwin_port(state, name);
    if (!--port->send_refs) darwin_object_port_drop(state, port);
    return DARWIN_KERN_INVALID_ADDRESS;
}

static int darwin_make_entry_rpc(KernelTask *task, const DarwinHost *darwin,
                                 uint64_t request_address, uint64_t response_address, uint32_t local,
                                 uint32_t sent, uint32_t capacity) {
    // Keep the source mapping stable from lookup through the backing
    // replacement. Unmap the temporary alias after dropping the lock:
    // darwin_mach_unmap goes back through the normal syscall dispatcher.
    DarwinSharedEntryMapping mapping = {0};
    unsigned held = kernel_lock_widen(task, KSYS_LOCK_MM_WRITE);
    int result = darwin_make_entry_locked(task, darwin, request_address, response_address, local,
                                          sent, capacity, &mapping);
    kernel_lock_narrow(task, held);
    if (mapping.size) darwin_mach_unmap(task, mapping.source, mapping.size);
    return result;
}

static int darwin_memory_entry_rpc(KernelTask *task, const DarwinHost *darwin,
                                    uint64_t request_address, uint64_t response_address, uint32_t local,
                                    uint32_t sent, uint32_t capacity) {
    if (sent != sizeof(DarwinMemoryEntryRequest) || capacity < sizeof(DarwinMemoryEntryReply))
        return DARWIN_KERN_NOT_SUPPORTED;
    const GuestMemory *memory = task->process->memory;
    DarwinMemoryEntryRequest request;
    if (guest_copy_in(memory, request_address, &request, sizeof(request)) ||
        guest_memory_prefix(memory, (GuestAddress){response_address}, sizeof(DarwinMemoryEntryReply), GUEST_WRITE) !=
            sizeof(DarwinMemoryEntryReply)) return DARWIN_KERN_INVALID_ADDRESS;
    if (request.descriptors != 1 || request.entry.type || request.entry.disposition != MACH_COPY_SEND)
        return MACH_SEND_INVALID_RIGHT;
    const uint64_t page = memory->page_size;
    DarwinMemoryEntryReply reply = {
        .header = {.bits = 18u << 8, .size = offsetof(DarwinMemoryEntryReply, trailer_type),
                   .local_port = local, .id = request.header.id + 100},
        .ndr = {[4] = 1}, .result = DARWIN_KERN_NO_SPACE, .trailer_size = 8,
    };
    DarwinPort *entry = darwin_port(&task->process->darwin, request.entry.name);
    if (!request.entry.name || (entry && entry->send_refs && entry->kind == DARWIN_PORT_MEMORY_ENTRY)) {
        if (entry) {
            uint64_t address = 0;
            reply.result = darwin_map_named(task, darwin, entry, &request, &address);
            reply.address = address;
        } else {
            reply.result = darwin_map_anonymous(task, darwin, &request, &reply);
        }
        if (reply.result) return darwin_vm_status(memory, response_address, reply.header, reply.result);
        if (!guest_copy_out(memory, response_address, &reply, sizeof(reply))) return DARWIN_KERN_SUCCESS;
        darwin_mach_unmap(task, reply.address, request.size);
        return DARWIN_KERN_INVALID_ADDRESS;
    }
    if (!darwin->map_memory_entry) return DARWIN_KERN_NOT_SUPPORTED;
    if (!entry || !entry->send_refs || entry->kind != DARWIN_PORT_SERVICE) return MACH_SEND_INVALID_RIGHT;
    const uint32_t allowed = (entry->service_flags & DARWIN_SERVICE_FLAG_WRITABLE_MEM) ? DARWIN_PROT_DEFAULT : 1u;
    // xpc_shmem_map asks for a mask of the available permissions. Keep the
    // bridge's read-only ceiling, including on a later mprotect or fork.
    enum { VM_PROT_IS_MASK = 0x40, VM_FLAGS_RETURN_DATA_ADDR = 0x100000 };
    if (request.maximum & VM_PROT_IS_MASK) request.maximum &= allowed;
    if (request.protection & VM_PROT_IS_MASK) request.protection &= request.maximum;
    // A page-aligned map already satisfies sub-page alignment masks. The
    // allocation tag does not alter access rights or placement.
    uint32_t flags = request.flags & ~((uint32_t)DARWIN_VM_ALIAS_MASK | VM_FLAGS_RETURN_DATA_ADDR);
    if (!request.size || request.size > 64 * 1024 * 1024 || (request.mask & ~(page - 1)) ||
        flags != DARWIN_VM_FLAGS_ANYWHERE || request.copy || (request.maximum & ~allowed) ||
        (request.protection & ~request.maximum) ||
        (request.inheritance && request.inheritance != VM_INHERIT_NONE) || (request.offset & (page - 1)))
        return DARWIN_KERN_NOT_SUPPORTED;
    uint32_t endpoint = entry->endpoint;
    uint64_t size = (request.size + page - 1) & ~(page - 1);
    GuestSyscall call = {.number = 222, .args = {request.address, size, request.protection,
                                                1 | LINUX_MAP_ANONYMOUS, UINT64_MAX, 0}};
    int64_t mapped = kernel_darwin_linux_syscall(task, &call).value;
    if (mapped >= 0) {
        reply.result = darwin->map_memory_entry(endpoint, (uint64_t)mapped, size, request.offset,
                                                request.protection, request.maximum);
        if (!reply.result && request.inheritance == VM_INHERIT_NONE) {
            unsigned restrictions = GUEST_NO_EXEC | ((request.maximum & 2) ? 0 : GUEST_SHARED_NO_WRITE) |
                                    (request.maximum ? 0 : GUEST_NO_ACCESS);
            reply.result = darwin_vm_no_inherit(task, (uint64_t)mapped, size, restrictions);
        }
        if (!reply.result) reply.address = (uint64_t)mapped;
        else darwin_mach_unmap(task, (uint64_t)mapped, size);
    }
    if (!guest_copy_out(memory, response_address, &reply, sizeof(reply))) return DARWIN_KERN_SUCCESS;
    if (!reply.result) darwin_mach_unmap(task, reply.address, size);
    return DARWIN_KERN_INVALID_ADDRESS;
}

static void darwin_process_remote_maps(KernelTask *task, const DarwinHost *darwin) {
    KernelProcessTable *table = kernel_cred_table(task->process);
    Instance *instance = task->process->instance;
    if (!table || !instance || !atomic_load(&table->records->darwin_remote_map_pending)) return;
    int32_t my_pid = kernel_getpid(task);
    for (unsigned i = 0; i < KERNEL_DARWIN_REMOTE_MAPS; ++i) {
        KernelDarwinRemoteMap *slot = &table->records->darwin_remote_maps[i];
        if (atomic_load(&slot->state) != 1u || slot->target_pid != my_pid) continue;
        uint32_t expected = 1u;
        if (!atomic_compare_exchange_strong(&slot->state, &expected, 3u)) continue;
        DarwinPort fake = {.kind = DARWIN_PORT_MEMORY_ENTRY, .send_refs = 1, .object = slot->object};
        DarwinMemoryEntryRequest req = {
            .address = slot->address, .size = slot->size, .mask = slot->mask,
            .flags = slot->flags, .offset = slot->offset, .copy = (uint8_t)slot->copy,
            .protection = slot->protection, .maximum = slot->maximum, .inheritance = slot->inheritance,
        };
        uint64_t mapped = 0;
        int err = DARWIN_KERN_INVALID_RIGHT;
        if (!kernel_object_receipt_take(instance->objects, slot->object)) {
            kernel_object_inflight_drop(instance->objects, slot->object);
            err = darwin_map_named(task, darwin, &fake, &req, &mapped);
            kernel_object_receipt_drop(instance->objects, slot->object);
        } else {
            kernel_object_inflight_drop(instance->objects, slot->object);
        }
        if (darwin && darwin->diag_log && err)
            darwin->diag_log("process_remote_map_err", my_pid, err, (int64_t)slot->size);
        slot->address = mapped;
        slot->result = err;
        atomic_store(&slot->state, 2u);
    }
}

static int darwin_remote_map_rpc(KernelTask *task, const DarwinHost *darwin, const DarwinPort *server,
                                 uint64_t request_address, uint64_t response_address, uint32_t local,
                                 uint32_t sent, uint32_t capacity) {
    if (server->watch_pid == kernel_getpid(task))
        return darwin_memory_entry_rpc(task, darwin, request_address, response_address, local, sent, capacity);
    if (sent != sizeof(DarwinMemoryEntryRequest) || capacity < sizeof(DarwinMemoryEntryReply))
        return DARWIN_KERN_NOT_SUPPORTED;
    const GuestMemory *memory = task->process->memory;
    DarwinMemoryEntryRequest request;
    if (guest_copy_in(memory, request_address, &request, sizeof(request)) ||
        guest_memory_prefix(memory, (GuestAddress){response_address}, sizeof(DarwinMemoryEntryReply), GUEST_WRITE) !=
            sizeof(DarwinMemoryEntryReply)) return DARWIN_KERN_INVALID_ADDRESS;
    if (request.descriptors != 1 || request.entry.type || request.entry.disposition != MACH_COPY_SEND)
        return MACH_SEND_INVALID_RIGHT;
    DarwinPort *entry = darwin_port(&task->process->darwin, request.entry.name);
    Instance *instance = task->process->instance;
    KernelProcessTable *table = kernel_cred_table(task->process);
    if (!entry || !entry->send_refs || entry->kind != DARWIN_PORT_MEMORY_ENTRY ||
        !kernel_object_valid(entry->object) || !instance || !table ||
        !darwin->unlock_before_wait || !darwin->lock_after_wait)
        return DARWIN_KERN_NOT_SUPPORTED;
    if (kernel_object_inflight_take(instance->objects, entry->object))
        return DARWIN_KERN_INVALID_RIGHT;
    KernelDarwinRemoteMap *slot = NULL;
    for (unsigned i = 0; i < KERNEL_DARWIN_REMOTE_MAPS; ++i) {
        uint32_t expected = 0u;
        if (atomic_compare_exchange_strong(&table->records->darwin_remote_maps[i].state, &expected, 4u)) {
            slot = &table->records->darwin_remote_maps[i];
            break;
        }
    }
    if (!slot) {
        kernel_object_inflight_drop(instance->objects, entry->object);
        return DARWIN_KERN_NO_SPACE;
    }
    slot->target_pid = server->watch_pid;
    slot->object = entry->object;
    slot->address = request.address;
    slot->size = request.size;
    slot->mask = request.mask;
    slot->offset = request.offset;
    slot->flags = request.flags;
    slot->copy = request.copy;
    slot->protection = request.protection;
    slot->maximum = request.maximum;
    slot->inheritance = request.inheritance;
    slot->result = DARWIN_KERN_FAILURE;
    atomic_fetch_add(&table->records->darwin_remote_map_pending, 1u);
    atomic_store(&slot->state, 1u);
    if (instance->wake) kernel_wake_ring_pid(instance->wake, server->watch_pid);

    KernelThreadBlocker wait;
    kernel_blocker_init(&wait);
    int64_t deadline = kernel_clock_monotonic_ns() + 5000000000LL;
    kernel_darwin_wait_unlock(task, darwin);
    while (atomic_load(&slot->state) != 2u && kernel_clock_monotonic_ns() < deadline) {
        kernel_blocker_reset(&wait);
        kernel_blocker_wait_until(&wait, kernel_clock_monotonic_ns() + 2000000LL);
    }
    kernel_darwin_wait_lock(task, darwin);
    kernel_blocker_destroy(&wait);

    atomic_fetch_sub(&table->records->darwin_remote_map_pending, 1u);
    uint32_t st = atomic_load(&slot->state);
    int32_t res = DARWIN_KERN_FAILURE;
    uint64_t mapped = 0;
    if (st == 2u) {
        res = slot->result;
        mapped = slot->address;
        atomic_store(&slot->state, 0u);
    } else {
        uint32_t expected = 1u;
        if (atomic_compare_exchange_strong(&slot->state, &expected, 0u))
            kernel_object_inflight_drop(instance->objects, entry->object);
    }
    DarwinMemoryEntryReply reply = {
        .header = {.bits = 18u << 8, .size = offsetof(DarwinMemoryEntryReply, trailer_type),
                   .local_port = local, .id = request.header.id + 100},
        .ndr = {[4] = 1}, .result = res, .address = mapped, .trailer_size = 8,
    };
    if (res) {
        if (darwin && darwin->diag_log)
            darwin->diag_log("remote_map_err", server->watch_pid, res, st);
        return darwin_vm_status(memory, response_address, reply.header, res);
    }
    return guest_copy_out(memory, response_address, &reply, sizeof(reply)) ?
           DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
}

typedef struct {
    GuestMemory *memory;
    const DarwinHost *darwin;
    const DarwinRemapRequest *request;
    DarwinRemapReply *reply;
} DarwinFixedEdit;

static int commit_fixed_remap(void *context) {
    DarwinFixedEdit *edit = context;
    const DarwinRemapRequest *r = edit->request;
    if (r->copy) return edit->darwin->remap_private(edit->memory, r->target, r->source, r->size);
    edit->reply->protection = DARWIN_PROT_DEFAULT;
    return edit->darwin->remap_shared(edit->memory, r->target, r->source, r->size, &edit->reply->maximum);
}

static int darwin_fixed_remap(GuestMemory *memory, const DarwinHost *darwin, const DarwinRemapRequest *request,
                              uint64_t reply_address, DarwinRemapReply *reply) {
    enum { RETURN_DATA_ADDR = 0x100000, ANON_RW = GUEST_READ | GUEST_WRITE | GUEST_ANONYMOUS };
    const uint64_t mask = memory->page_size - 1;
    if (request->mask || (request->flags & ~RETURN_DATA_ADDR) != DARWIN_VM_FLAGS_OVERWRITE)
        return DARWIN_KERN_NOT_SUPPORTED;
    if (request->copy) {
        if (!darwin->remap_private || request->copy != 1 || request->inheritance) return DARWIN_KERN_NOT_SUPPORTED;
    } else if (!darwin->remap_shared || request->inheritance != VM_INHERIT_NONE) {
        return DARWIN_KERN_NOT_SUPPORTED;
    }
    uint64_t size = request->size, source = request->source, target = request->target;
    if (!size || ((source | target | size) & mask) || !guest_user_range((GuestAddress){source}, size) ||
        !guest_user_range((GuestAddress){target}, size) ||
        (target < reply_address + sizeof(DarwinRemapReply) && reply_address < target + size))
        return DARWIN_KERN_INVALID_ADDRESS;
    size_t source_index, target_index;
    if (!mm_find_region(memory, source, &source_index) || !mm_find_region(memory, target, &target_index))
        return DARWIN_KERN_INVALID_ADDRESS;
    GuestRegion from = *guest_region_at(memory, source_index), to = *guest_region_at(memory, target_index);
    if (target + size > to.start.value + to.size || to.permissions != ANON_RW || kernel_object_valid(to.object))
        return DARWIN_KERN_PROTECTION_FAILURE;
    if (request->copy) {
        if (source + size > from.start.value + from.size ||
            (from.permissions & (GUEST_READ | GUEST_EXEC | GUEST_WRITE)) != (GUEST_READ | GUEST_EXEC))
            return DARWIN_KERN_PROTECTION_FAILURE;
    } else {
        // A growing arena can contain a previous non-inherited alias followed
        // by fresh anonymous pages. Only replace a disjoint, single host span
        // so a failed host remap cannot leave a partially overwritten target.
        if ((source < target + size && target < source + size) ||
            guest_memory_piece(memory, source, size) != size || guest_memory_piece(memory, target, size) != size)
            return DARWIN_KERN_INVALID_ADDRESS;
        uint64_t at = source;
        while (at < source + size) {
            if (!mm_find_region(memory, at, &source_index)) return DARWIN_KERN_INVALID_ADDRESS;
            const GuestRegion *part = guest_region_at(memory, source_index);
            if ((part->permissions & ~GUEST_DONTFORK) != ANON_RW || kernel_object_valid(part->object))
                return DARWIN_KERN_PROTECTION_FAILURE;
            at = part->start.value + part->size;
        }
    }

    DarwinFixedEdit edit = {memory, darwin, request, reply};
    unsigned permissions = request->copy ? GUEST_READ | GUEST_EXEC : ANON_RW | GUEST_DONTFORK;
    int result = mm_replace_private(memory, target, size, permissions, commit_fixed_remap, &edit);
    return result < 0 ? DARWIN_KERN_NO_SPACE : result;
}

static int darwin_shared_remap(KernelTask *task, const DarwinHost *darwin,
                                const DarwinRemapRequest *request, DarwinRemapReply *reply) {
    GuestMemory *memory = task->process->memory;
    const uint64_t page_mask = memory->page_size - 1;
    const uint64_t size = request->size, source = request->source;
    if (!darwin->remap_shared || request->inheritance || request->mask ||
        request->flags != DARWIN_VM_FLAGS_ANYWHERE) return DARWIN_KERN_NOT_SUPPORTED;
    if (!size || ((source | size) & page_mask) || !guest_user_range((GuestAddress){source}, size))
        return DARWIN_KERN_INVALID_ADDRESS;
    size_t index;
    unsigned held = kernel_lock_widen(task, KSYS_LOCK_MM_READ);
    int found = mm_find_region(memory, source, &index);
    GuestRegion from = found ? *guest_region_at(memory, index) : (GuestRegion){0};
    kernel_lock_narrow(task, held);
    if (!found) return DARWIN_KERN_INVALID_ADDRESS;
    uint64_t offset = source - from.start.value;
    if (size > from.size - offset || from.offset > UINT64_MAX - offset) return DARWIN_KERN_INVALID_ADDRESS;
    if (!(from.permissions & GUEST_READ) || (from.permissions & GUEST_EXEC))
        return DARWIN_KERN_PROTECTION_FAILURE;
    if (!(from.permissions & GUEST_SHARED)) {
        Instance *instance = task->process->instance;
        if (!instance || !darwin->map_shared_object) return DARWIN_KERN_PROTECTION_FAILURE;
        int64_t handle = -1;
        if (host_memory_create(size, &handle)) return DARWIN_KERN_NO_SPACE;
        void *view = host_memory_map(handle, size);
        int err = view ? host_memory_grow(handle, view, 0, size) : -LINUX_ENOMEM;
        if (!err && guest_copy_in(memory, source, view, size)) err = -LINUX_EFAULT;
        if (view) host_memory_unmap(view, size);
        KernelObjectKey source_obj;
        KernelObjectId entry_object = {0};
        if (!err)
            err = kernel_instance_register_darwin_backing(instance, KERNEL_OBJECT_DARWIN_MEMORY, handle, size,
                                                          &source_obj, &entry_object);
        uint64_t tmp_va = 0;
        int promoted = 0;
        if (!err) {
            const MmSource src = {.host_file = handle, .writable = 1, .object = source_obj};
            int64_t tmp = darwin->map_shared_object(&src, 0, size, mm_linux_prot_from_perms(from.permissions));
            if (tmp >= 0) {
                tmp_va = (uint64_t)tmp;
                held = kernel_lock_widen(task, KSYS_LOCK_MM_WRITE);
                if (mm_find_region(memory, source, &index)) {
                    const GuestRegion *cur = guest_region_at(memory, index);
                    uint64_t cur_off = source - cur->start.value;
                    if (!(cur->permissions & GUEST_SHARED) && (cur->permissions & GUEST_READ) &&
                        !(cur->permissions & GUEST_EXEC) && size <= cur->size - cur_off) {
                        DarwinSharedEntryMapping mapping = {darwin, memory, source, tmp_va, size};
                        err = mm_replace_shared_object(memory, source, size, cur->permissions, entry_object,
                                                       darwin_remap_entry_backing, &mapping);
                        if (!err) promoted = 1;
                    } else {
                        err = -LINUX_EAGAIN;
                    }
                } else {
                    err = -LINUX_EFAULT;
                }
                kernel_lock_narrow(task, held);
            } else {
                err = (int)tmp;
            }
        }
        host_memory_close(handle);
        if (tmp_va) darwin_mach_unmap(task, tmp_va, size);
        if (err || !promoted) {
            if (kernel_object_valid(entry_object)) kernel_object_put(instance->objects, entry_object);
            return err == -LINUX_EFAULT ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_NO_SPACE;
        }
        held = kernel_lock_widen(task, KSYS_LOCK_MM_READ);
        found = mm_find_region(memory, source, &index);
        from = found ? *guest_region_at(memory, index) : (GuestRegion){0};
        kernel_lock_narrow(task, held);
        if (!found || !(from.permissions & GUEST_SHARED)) return DARWIN_KERN_INVALID_ADDRESS;
        offset = source - from.start.value;
        if (size > from.size - offset || from.offset > UINT64_MAX - offset) return DARWIN_KERN_INVALID_ADDRESS;
    }
    uint32_t protection = 1u | (from.permissions & GUEST_WRITE ? 2u : 0u);

    // Reserve an address through the VMIA allocator, then record the alias with the same object and offset.
    GuestSyscall map = {.number = 222, .args = {request->target, size, protection,
                                              2 | LINUX_MAP_ANONYMOUS, UINT64_MAX, 0}};
    int64_t target = kernel_darwin_linux_syscall(task, &map).value;
    if (target < 0) return DARWIN_KERN_NO_SPACE;
    unsigned permissions = from.permissions & (GUEST_READ | GUEST_WRITE | GUEST_ANONYMOUS | GUEST_SHARED |
                                                GUEST_SHARED_NO_WRITE | GUEST_NO_EXEC);
    uint32_t maximum;
    // Allocating the destination temporarily released the locks. Revalidate
    // the source before publishing an alias of the original object.
    held = kernel_lock_widen(task, KSYS_LOCK_MM_WRITE);
    int result = DARWIN_KERN_INVALID_ADDRESS;
    if (mm_find_region(memory, source, &index)) {
        const GuestRegion *current = guest_region_at(memory, index);
        uint64_t delta = source - current->start.value;
        if (kernel_object_same(current->object, from.object) && current->permissions == from.permissions &&
            size <= current->size - delta && current->offset <= UINT64_MAX - delta &&
            current->offset + delta == from.offset + offset)
            result = mm_record_map_object(memory, (uint64_t)target, size, permissions, from.object, from.offset + offset)
                     ? DARWIN_KERN_NO_SPACE : darwin->remap_shared(memory, (uint64_t)target, source, size, &maximum);
    }
    kernel_lock_narrow(task, held);
    if (result) {
        darwin_mach_unmap(task, (uint64_t)target, size);
    } else {
        reply->address = (uint64_t)target;
        reply->protection = protection;
        reply->maximum = permissions & GUEST_SHARED_NO_WRITE ? maximum & ~2u : maximum;
        if (permissions & GUEST_NO_EXEC) reply->maximum &= ~4u;
    }
    return result;
}

static int darwin_remap_rpc(KernelTask *task, const DarwinHost *darwin, uint64_t address,
                             uint32_t local, uint32_t sent, uint32_t capacity) {
    GuestMemory *memory = task->process->memory;
    DarwinRemapRequest request;
    if (sent != sizeof(request) || capacity < sizeof(DarwinRemapReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, address, &request, sizeof(request)) ||
        guest_memory_prefix(memory, (GuestAddress){address}, sizeof(DarwinRemapReply), GUEST_WRITE) !=
            sizeof(DarwinRemapReply)) return DARWIN_KERN_INVALID_ADDRESS;
    if (request.descriptors != 1 || request.task.type || request.task.disposition != MACH_COPY_SEND ||
        request.task.name != DARWIN_TASK_SELF) return MACH_SEND_INVALID_RIGHT;
    DarwinMachHeader reply_header = {.bits = 18u << 8, .local_port = local, .id = request.header.id + 100};
    DarwinRemapReply reply = {.ndr = {[4] = 1}, .address = request.target, .protection = 5, .maximum = 5,
                              .trailer_size = 8};
    int result;
    int fixed = (request.flags & DARWIN_VM_FLAGS_OVERWRITE) != 0;
    if (fixed || request.copy) {
        unsigned held = kernel_lock_widen(task, KSYS_LOCK_MM_WRITE);
        result = darwin_fixed_remap(memory, darwin, &request, address, &reply);
        kernel_lock_narrow(task, held);
    } else {
        result = darwin_shared_remap(task, darwin, &request, &reply);
    }
    if (result) {
        reply_header.size = offsetof(DarwinMachStatusReply, trailer_type);
        DarwinMachStatusReply error = {.header = reply_header, .ndr = {[4] = 1}, .result = result, .trailer_size = 8};
        return guest_copy_out(memory, address, &error, sizeof(error)) ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
    }
    reply_header.size = offsetof(DarwinRemapReply, trailer_type);
    reply.header = reply_header;
    if (!guest_copy_out(memory, address, &reply, sizeof(reply))) return DARWIN_KERN_SUCCESS;
    if (!fixed && !request.copy) darwin_mach_unmap(task, reply.address, request.size);
    return DARWIN_KERN_INVALID_ADDRESS;
}

static int darwin_service_reply(KernelTask *task, const DarwinHost *darwin,
                                uint32_t service_flags, unsigned char *native, uint32_t local,
                                uint64_t address, uint32_t capacity) {
    DarwinMachHeader header;
    memcpy(&header, native, sizeof(header));
    if (header.size < sizeof(header) || header.size > MACH_MESSAGE_MAX || header.remote_port)
        return DARWIN_KERN_NOT_SUPPORTED;
    size_t aligned = (header.size + 3) & ~(size_t)3;
    uint32_t trailer;
    memcpy(&trailer, native + aligned + 4, sizeof(trailer));
    if (trailer < 8 || trailer > 128) return MACH_RECEIVE_INVALID_DATA;
    size_t full = aligned + trailer;
    const GuestMemory *memory = task->process->memory;
    if (full > capacity) return MACH_RECEIVE_TOO_LARGE;
    if (guest_memory_prefix(memory, (GuestAddress){address}, full, GUEST_WRITE) != full)
        return MACH_RECEIVE_INVALID_DATA;

    unsigned char *output = malloc(full);
    if (!output) return DARWIN_KERN_NO_SPACE;
    memcpy(output, native, full);
    header.local_port = local;
    header.voucher = 0;
    memcpy(output, &header, sizeof(header));
    struct { uint32_t name, right; } imported[16];
    uint32_t imports = 0;
    struct { uint64_t address, size; } mappings[16];
    uint32_t mapped = 0;
    int result = DARWIN_KERN_SUCCESS;
    if (header.bits & 0x80000000u) {
        uint32_t descriptors = 0;
        size_t offset = sizeof(header);
        if (header.size - offset < sizeof(descriptors)) result = MACH_RECEIVE_INVALID_DATA;
        else memcpy(&descriptors, native + offset, sizeof(descriptors));
        offset += sizeof(descriptors);
        if (descriptors > 16) result = DARWIN_KERN_NOT_SUPPORTED;
        for (uint32_t i = 0; !result && i < descriptors; ++i) {
            if (offset > header.size || header.size - offset < sizeof(DarwinMachPortDescriptor)) {
                result = MACH_RECEIVE_INVALID_DATA;
                break;
            }
            unsigned type = native[offset + offsetof(DarwinMachPortDescriptor, type)];
            if (type == 0) {
                DarwinMachPortDescriptor descriptor;
                memcpy(&descriptor, native + offset, sizeof(descriptor));
                if (descriptor.name && descriptor.disposition == MACH_MOVE_SEND) {
                    DarwinPort *port = darwin_import_service(&task->process->darwin, darwin, service_flags, descriptor.name);
                    memset(native + offset, 0, sizeof(descriptor.name));
                    if (!port) { result = DARWIN_KERN_NO_SPACE; break; }
                    ++port->send_refs;
                    imported[imports].name = port->name;
                    imported[imports++].right = 0;
                    descriptor.name = port->name;
                } else if (descriptor.name && descriptor.disposition == MACH_MOVE_RECEIVE && darwin->service_receiver_adopt) {
                    DarwinAbiState *state = &task->process->darwin;
                    uint32_t name = darwin_receive_port(state, 0, 16, 0);
                    if (!name) { result = DARWIN_KERN_NO_SPACE; break; }
                    DarwinPort *port = darwin_port(state, name);
                    result = darwin->service_receiver_adopt(name, descriptor.name, &port->receiver);
                    if (result) { *port = (DarwinPort){0}; break; }
                    port->endpoint = descriptor.name;
                    port->service_flags = service_flags;
                    memset(native + offset, 0, sizeof(descriptor.name));
                    imported[imports].name = name;
                    imported[imports++].right = 1;
                    descriptor.name = name;
                } else if (descriptor.name) {
                    result = DARWIN_KERN_NOT_SUPPORTED;
                    break;
                }
                memcpy(output + offset, &descriptor, sizeof(descriptor));
                offset += sizeof(descriptor);
            } else if ((type == 1 || type == 3) && header.size - offset >= sizeof(DarwinMachOolDescriptor)) {
                DarwinMachOolDescriptor descriptor;
                memcpy(&descriptor, native + offset, sizeof(descriptor));
                if (descriptor.size > 8 * 1024 * 1024 || (descriptor.size && !descriptor.address)) {
                    result = DARWIN_KERN_NOT_SUPPORTED;
                    break;
                }
                if (descriptor.size) {
                    size_t length = (descriptor.size + memory->page_size - 1) & ~(memory->page_size - 1);
                    GuestSyscall map = {.number = 222, .args = {0, length, 3, 2 | LINUX_MAP_ANONYMOUS, UINT64_MAX, 0}};
                    int64_t base = kernel_darwin_linux_syscall(task, &map).value;
                    if (base < 0) { result = DARWIN_KERN_NO_SPACE; break; }
                    mappings[mapped].address = (uint64_t)base;
                    mappings[mapped++].size = length;
                    if (guest_copy_out(memory, base, (const void *)(uintptr_t)descriptor.address, descriptor.size)) {
                        result = MACH_RECEIVE_INVALID_DATA;
                        break;
                    }
                    descriptor.address = (uint64_t)base;
                } else {
                    descriptor.address = 0;
                }
                descriptor.deallocate = 1;
                memcpy(output + offset, &descriptor, sizeof(descriptor));
                offset += sizeof(descriptor);
            } else {
                result = DARWIN_KERN_NOT_SUPPORTED;
            }
        }
    }
    if (!result && guest_copy_out(memory, address, output, full)) result = MACH_RECEIVE_INVALID_DATA;
    if (result) {
        while (mapped) {
            --mapped;
            darwin_mach_unmap(task, mappings[mapped].address, mappings[mapped].size);
        }
        while (imports) {
            --imports;
            const uint64_t drop[] = {DARWIN_TASK_SELF, imported[imports].name, imported[imports].right, UINT32_MAX, 0, 0};
            darwin_port_mod_refs(&task->process->darwin, darwin, drop);
        }
    }
    free(output);
    return result;
}

typedef struct {
    void *bytes;
    uint64_t guest_address;
    uint32_t guest_size, temporary_right;
    uint32_t move_name, connection;
    uint32_t *array_rights, array_count;
} DarwinDisplayCopy;

// Share only the backing named by the memory entry. Never export the worker's
// address space or widen a read-only entry to a writable memory object.
static int darwin_service_memory_entry(KernelTask *task, const DarwinHost *darwin, DarwinPort *port,
                                       uint32_t *right) {
    Instance *instance = task->process->instance;
    KernelObjectKey key;
    if (!instance || !instance->fetch_handle || !darwin->service_memory_entry ||
        kernel_object_key(instance->objects, port->object, &key) || key.kind != KERNEL_OBJECT_DARWIN_MEMORY)
        return MACH_SEND_INVALID_RIGHT;
    uint64_t size = key.key[1] & ~UINT64_C(1);
    if (!size || size > 64 * 1024 * 1024 || size % task->process->memory->page_size)
        return MACH_SEND_INVALID_DATA;
    int64_t handle;
    if (instance->fetch_handle(instance, (int64_t)key.key[0], 0, &handle)) return MACH_SEND_INVALID_RIGHT;
    void *view = host_memory_map(handle, size);
    host_memory_close(handle);
    if (!view) return DARWIN_KERN_NO_SPACE;
    int result = darwin->service_memory_entry(view, size, !(key.key[1] & 1), right);
    host_memory_unmap(view, size);
    return result;
}

static int darwin_service_descriptors(KernelTask *task, const DarwinHost *darwin, const DarwinPort *server,
                                      unsigned char *message, uint32_t sent, DarwinDisplayCopy copies[16]) {
    DarwinAbiState *state = &task->process->darwin;
    size_t offset = sizeof(DarwinMachHeader);
    size_t remaining_ool = 8 * 1024 * 1024;
    uint32_t service_flags = server->service_flags;
    uint32_t count;
    if (sent - offset < sizeof(count)) return MACH_SEND_INVALID_DATA;
    memcpy(&count, message + offset, sizeof(count));
    offset += sizeof(count);
    if (count > 16 || count > (sent - offset) / sizeof(DarwinMachPortDescriptor)) return MACH_SEND_INVALID_DATA;
    for (uint32_t i = 0; i < count; ++i) {
        if (sent - offset < sizeof(DarwinMachPortDescriptor)) return MACH_SEND_INVALID_DATA;
        DarwinMachPortDescriptor descriptor;
        memcpy(&descriptor, message + offset, sizeof(descriptor));
        if (descriptor.type == 1 || descriptor.type == 2 || descriptor.type == 3) {
            DarwinMachOolDescriptor data;
            if (sent - offset < sizeof(data)) return MACH_SEND_INVALID_DATA;
            memcpy(&data, message + offset, sizeof(data));
            uint32_t bytes = data.size;
            if (descriptor.type == 2) {
                if (!(service_flags & DARWIN_SERVICE_FLAG_GRAPHICS) || data.pad != MACH_COPY_SEND ||
                    data.size > 4096) return DARWIN_KERN_NOT_SUPPORTED;
                bytes *= sizeof(uint32_t);
            }
            if (data.copy > 1 || bytes > remaining_ool) return DARWIN_KERN_NOT_SUPPORTED;
            if (bytes) {
                copies[i].bytes = malloc(bytes);
                if (!copies[i].bytes) return DARWIN_KERN_NO_SPACE;
                if (guest_copy_in(task->process->memory, data.address, copies[i].bytes, bytes))
                    return MACH_SEND_INVALID_DATA;
                if (descriptor.type == 2) {
                    uint32_t *names = copies[i].bytes;
                    copies[i].array_rights = calloc(data.size, sizeof(*names));
                    if (!copies[i].array_rights) return DARWIN_KERN_NO_SPACE;
                    copies[i].array_count = data.size;
                    for (uint32_t n = 0; n < data.size; ++n) {
                        if (!names[n] || names[n] == UINT32_MAX) continue;
                        DarwinPort *port = darwin_port(state, names[n]);
                        if (!port || !port->send_refs) return MACH_SEND_INVALID_RIGHT;
                        if (port->kind == DARWIN_PORT_SERVICE) names[n] = port->endpoint;
                        else if (port->kind == DARWIN_PORT_MEMORY_ENTRY) {
                            int error = darwin_service_memory_entry(task, darwin, port, &copies[i].array_rights[n]);
                            if (error) return error;
                            names[n] = copies[i].array_rights[n];
                        } else return MACH_SEND_INVALID_RIGHT;
                    }
                }
                if (data.deallocate) {
                    copies[i].guest_address = data.address;
                    copies[i].guest_size = bytes;
                }
            }
            remaining_ool -= bytes;
            data.address = (uintptr_t)copies[i].bytes;
            data.deallocate = 0;
            memcpy(message + offset, &data, sizeof(data));
            offset += sizeof(data);
            continue;
        }
        if (descriptor.type != 0) return DARWIN_KERN_NOT_SUPPORTED;
        if (descriptor.name == DARWIN_TASK_SELF && darwin->host_task_port &&
            descriptor.disposition == MACH_COPY_SEND) {
            descriptor.name = darwin->host_task_port();
        } else if (descriptor.name) {
            DarwinPort *port = darwin_port(state, descriptor.name);
            if (!port) return MACH_SEND_INVALID_RIGHT;
            if (descriptor.disposition == MACH_MOVE_RECEIVE && (service_flags & DARWIN_SERVICE_FLAG_CONNECTIONS) &&
                darwin->service_connection_create && darwin->service_connection_cancel) {
                // Only an unused connection can be represented by a fresh host port.
                uint32_t type = port->options & DARWIN_MPO_PORT_TYPE;
                if (port->kind != DARWIN_PORT_RECEIVE || !port->send_refs || port->send_once_refs ||
                    port->messages || port->receivers || port->senders || port->sets || port->channel ||
                    port->receiver || port->timer || (port->options & DARWIN_MPO_IMMOVABLE_RECEIVE) ||
                    (type && type != DARWIN_MPO_CONNECTION_PORT && type != DARWIN_MPO_CONNECTION_PORT_WITH_PORT_ARRAY))
                    return MACH_SEND_INVALID_RIGHT;
                for (uint32_t j = 0; j < i; ++j)
                    if (copies[j].move_name == port->name) return MACH_SEND_INVALID_RIGHT;
                int result = darwin->service_connection_create(server->endpoint, &copies[i].connection);
                if (result) return result;
                copies[i].move_name = port->name;
                descriptor.name = copies[i].connection;
            } else if (port->kind == DARWIN_PORT_SURFACE && port->send_refs &&
                       descriptor.disposition == MACH_COPY_SEND && (service_flags & DARWIN_SERVICE_FLAG_GRAPHICS)) {
                int error = kernel_darwin_surface_send(task, darwin, port->object, &copies[i].temporary_right);
                if (error) return error;
                descriptor.name = copies[i].temporary_right;
            } else if (port->kind == DARWIN_PORT_MEMORY_ENTRY && port->send_refs &&
                       descriptor.disposition == MACH_COPY_SEND && (service_flags & DARWIN_SERVICE_FLAG_GRAPHICS)) {
                int error = darwin_service_memory_entry(task, darwin, port, &copies[i].temporary_right);
                if (error) return error;
                descriptor.name = copies[i].temporary_right;
            } else if (port->kind == DARWIN_PORT_TASK_ID_TOKEN && port->send_refs && descriptor.disposition == MACH_COPY_SEND &&
                (service_flags & DARWIN_SERVICE_FLAG_GRAPHICS) && darwin->service_self_identity) {
                KernelProcessTable *table = kernel_cred_table(task->process);
                KernelPidRecord self;
                if (port->watch_pid != kernel_getpid(task) || !table || !port->watch_identity ||
                    kernel_ptable_get(table, task->process->pid, &self) || self.identity != port->watch_identity)
                    return MACH_SEND_INVALID_RIGHT;
                int result = darwin->service_self_identity(&copies[i].temporary_right);
                if (result) return result;
                descriptor.name = copies[i].temporary_right;
            } else if (port->kind == DARWIN_PORT_SERVICE && port->send_refs && descriptor.disposition == MACH_COPY_SEND) {
                descriptor.name = port->endpoint;
            } else if (port->kind == DARWIN_PORT_RECEIVE && darwin->service_receiver_open &&
                       (descriptor.disposition == MACH_MAKE_SEND ||
                        (descriptor.disposition == MACH_COPY_SEND && port->send_refs))) {
                if (!port->receiver) {
                    int result = darwin->service_receiver_open(port->name, 0, &port->endpoint, &port->receiver);
                    if (result) return result;
                    port->service_flags = service_flags;
                }
                descriptor.name = port->endpoint;
                descriptor.disposition = MACH_MAKE_SEND;
            } else {
                return MACH_SEND_INVALID_RIGHT;
            }
        }
        memcpy(message + offset, &descriptor, sizeof(descriptor));
        offset += sizeof(descriptor);
    }
    return 0;
}

static uint64_t darwin_remap_host_pointer(KernelTask *task, const DarwinHost *darwin,
                                          uint64_t host_addr) {
    GuestMemory *memory = task->process->memory;
    DarwinAbiState *state = &task->process->darwin;
    if (!darwin->remap_host_into_guest || !darwin->query_host_iokit_region) return host_addr;
    size_t existing_region;
    if (mm_find_region(memory, host_addr, &existing_region)) return host_addr;
    for (uint32_t i = 0; i < state->host_remap_count; ++i) {
        uint64_t hb = state->host_remaps[i].host_base;
        uint64_t sz = state->host_remaps[i].size;
        if (host_addr >= hb && host_addr < hb + sz)
            return state->host_remaps[i].guest_base + (host_addr - hb);
    }
    uint64_t region_base = 0, region_size = 0;
    if (!darwin->query_host_iokit_region(host_addr, &region_base, &region_size)) return host_addr;
    uint64_t page_mask = memory->page_size - 1;
    uint64_t aligned_size = (region_size + page_mask) & ~page_mask;
    GuestSyscall map = {.number = 222, .args = {0, aligned_size, 3, 2 | LINUX_MAP_ANONYMOUS, UINT64_MAX, 0}};
    int64_t target = kernel_darwin_linux_syscall(task, &map).value;
    if (target < 0) return host_addr;
    uint32_t max_prot = 0;
    if (darwin->remap_host_into_guest(memory, (uint64_t)target, region_base, aligned_size, &max_prot)) {
        darwin_mach_unmap(task, (uint64_t)target, aligned_size);
        return host_addr;
    }
    if (state->host_remap_count < sizeof(state->host_remaps) / sizeof(state->host_remaps[0])) {
        uint32_t idx = state->host_remap_count++;
        state->host_remaps[idx].host_base = region_base;
        state->host_remaps[idx].guest_base = (uint64_t)target;
        state->host_remaps[idx].size = aligned_size;
    }
    return (uint64_t)target + (host_addr - region_base);
}

static int darwin_service_rpc(KernelTask *task, const DarwinHost *darwin,
                              DarwinPort *server, DarwinPort *reply, uint64_t address, uint32_t sent,
                              uint32_t capacity, uint32_t bits, uint32_t options, uint32_t id) {
    if (!darwin->service_exchange || !darwin->service_discard || !darwin->service_release ||
        sent < sizeof(DarwinMachHeader) || sent > MACH_MESSAGE_MAX ||
        (bits & 255) != MACH_COPY_SEND || ((bits >> 8) & 255) != (reply ? MACH_MAKE_SEND_ONCE : 0u))
        return DARWIN_KERN_NOT_SUPPORTED;
    // A send with a reply right need not receive on the same trap. Route the
    // later reply through the receive queue used by external notifications.
    int split = reply && !(options & MACH_RECEIVE);
    if (split && !reply->receiver) {
        if (!darwin->service_receiver_open) return DARWIN_KERN_NOT_SUPPORTED;
        int error = darwin->service_receiver_open(reply->name, 1, &reply->endpoint, &reply->receiver);
        if (error) return error;
        reply->service_flags = server->service_flags;
    }
    unsigned char *native = calloc(1, MACH_MESSAGE_MAX + 128);
    if (!native) return DARWIN_KERN_NO_SPACE;
    DarwinDisplayCopy copies[16] = {0};
    int result = guest_copy_in(task->process->memory, address, native, sent) ? MACH_SEND_INVALID_DATA : 0;
    if (!result && bits & 0x80000000u)
        result = darwin_service_descriptors(task, darwin, server, native, sent, copies);
    uint64_t ool_out_guest = 0, ool_out_size = 0;
    if (!result && id == 2865 && sent >= 40 && !(bits & 0x80000000u)) {
        GuestMemory *memory = task->process->memory;
        uint32_t scalar_cnt = 0;
        memcpy(&scalar_cnt, native + 36, 4);
        size_t pos = 40 + (size_t)scalar_cnt * 8;
        if (scalar_cnt <= 16 && pos + 4 <= sent) {
            uint32_t in_sz = 0;
            memcpy(&in_sz, native + pos, 4);
            pos += 4;
            size_t in_padded = (in_sz + 3u) & ~3u;
            if (in_sz <= DARWIN_IO_INBAND_MAX && pos + in_padded <= sent) {
                for (uint32_t off = 0; off + 8 <= in_sz; off += 8) {
                    uint64_t val = 0;
                    memcpy(&val, native + pos + off, 8);
                    if (val >= UINT64_C(0x100000000)) {
                        DarwinAbiState *st = &task->process->darwin;
                        int matched_remap = 0;
                        for (uint32_t ri = 0; ri < st->host_remap_count; ++ri) {
                            uint64_t gb = st->host_remaps[ri].guest_base;
                            uint64_t sz = st->host_remaps[ri].size;
                            if (val >= gb && val < gb + sz) {
                                uint64_t host_va = st->host_remaps[ri].host_base + (val - gb);
                                memcpy(native + pos + off, &host_va, 8);
                                matched_remap = 1;
                                break;
                            }
                        }
                        size_t ridx;
                        if (!matched_remap && !(val & (memory->page_size - 1)) &&
                            mm_find_region(memory, val, &ridx)) {
                            uint64_t host_va = (uint64_t)(uintptr_t)guest_memory_data(memory, val);
                            memcpy(native + pos + off, &host_va, 8);
                        }
                    }
                }
                pos += in_padded;
                if (pos + 40 <= sent) {
                    uint64_t ool_in = 0, ool_in_sz = 0, ool_out = 0, ool_out_sz = 0;
                    memcpy(&ool_in, native + pos, 8);
                    memcpy(&ool_in_sz, native + pos + 8, 8);
                    memcpy(&ool_out, native + pos + 24, 8);
                    memcpy(&ool_out_sz, native + pos + 32, 8);
                    size_t ridx;
                    if (ool_in && ool_in_sz && mm_find_region(memory, ool_in, &ridx)) {
                        uint64_t host_in = (uint64_t)(uintptr_t)guest_memory_data(memory, ool_in);
                        memcpy(native + pos, &host_in, 8);
                    }
                    if (ool_out && ool_out_sz && mm_find_region(memory, ool_out, &ridx)) {
                        ool_out_guest = ool_out;
                        ool_out_size = ool_out_sz;
                        uint64_t host_out = (uint64_t)(uintptr_t)guest_memory_data(memory, ool_out);
                        memcpy(native + pos + 24, &host_out, 8);
                    }
                }
            }
        }
    }
    if (!result) {
        DarwinMachHeader header = {.bits = bits, .size = sent, .id = (int32_t)id,
                                   .local_port = split ? reply->endpoint : 0};
        memcpy(native, &header, sizeof(header));
        uint32_t endpoint = server->endpoint;
        uint32_t service_flags = server->service_flags;
        uint32_t reply_name = reply && !split ? reply->name : 0;
        kernel_darwin_wait_unlock(task, darwin);
        result = darwin->service_exchange(endpoint, service_flags, native, sent,
                                          reply_name ? MACH_MESSAGE_MAX + 128 : 0, options);
        kernel_darwin_wait_lock(task, darwin);
        // A receive-side error can follow a successful send. In both cases the sender
        // transferred ownership of any guest ranges marked for deallocation.
        if (!result || ((uint32_t)result & 0xffffc000u) == 0x10004000u) {
            uint64_t mask = task->process->memory->page_size - 1;
            for (size_t i = 0; i < sizeof(copies) / sizeof(copies[0]); ++i) {
                if (copies[i].move_name) {
                    DarwinPort *port = kernel_darwin_receive_port(&task->process->darwin, copies[i].move_name);
                    if (port && port->send_refs) {
                        darwin_mach_clear(&task->process->darwin, darwin, port);
                        port->kind = DARWIN_PORT_SERVICE;
                        port->endpoint = copies[i].connection;
                        port->service_flags = service_flags & ~DARWIN_SERVICE_FLAG_CONNECTIONS;
                    } else {
                        darwin->service_release(copies[i].connection);
                    }
                    copies[i].connection = 0;
                }
                if (!copies[i].guest_size) continue;
                uint64_t prefix = copies[i].guest_address & mask;
                darwin_mach_unmap(task, copies[i].guest_address - prefix, prefix + copies[i].guest_size);
            }
        }
        if (!result && reply_name) {
            if (id == 2863 && darwin->remap_host_into_guest) {
#pragma pack(push, 4)
                typedef struct {
                    DarwinMachHeader header;
                    uint8_t ndr[8];
                    int32_t ret_code;
                    uint64_t address;
                    uint64_t size;
                } IoMapMemoryReply;
#pragma pack(pop)
                IoMapMemoryReply map_reply;
                memcpy(&map_reply, native, sizeof(map_reply));
                GuestMemory *memory = task->process->memory;
                if (!(map_reply.header.bits & 0x80000000u) &&
                    map_reply.header.size >= sizeof(map_reply) &&
                    !map_reply.ret_code && map_reply.size &&
                    (map_reply.address < memory->fixed_start ||
                     map_reply.address > memory->fixed_end ||
                     map_reply.size > memory->fixed_end - map_reply.address)) {
                    uint64_t page_mask = memory->page_size - 1;
                    uint64_t page_off = map_reply.address & page_mask;
                    uint64_t host_base = map_reply.address - page_off;
                    uint64_t aligned_size = (page_off + map_reply.size + page_mask) & ~page_mask;
                    GuestSyscall map = {.number = 222, .args = {0, aligned_size, 3, 2 | LINUX_MAP_ANONYMOUS, UINT64_MAX, 0}};
                    int64_t target = kernel_darwin_linux_syscall(task, &map).value;
                    uint32_t max_prot = 0;
                    if (target >= 0 &&
                        !darwin->remap_host_into_guest(memory, (uint64_t)target, host_base, aligned_size, &max_prot)) {
                        map_reply.address = (uint64_t)target + page_off;
                        memcpy(native, &map_reply, sizeof(map_reply));
                    } else if (target >= 0) {
                        darwin_mach_unmap(task, (uint64_t)target, aligned_size);
                    }
                }
            }
            if (id == 2865 && darwin->remap_host_into_guest && darwin->query_host_iokit_region) {
                DarwinMachHeader rhdr;
                memcpy(&rhdr, native, sizeof(rhdr));
                if (!(rhdr.bits & 0x80000000u) && rhdr.size >= 40) {
                    int32_t retcode = 0;
                    uint32_t out_sz = 0;
                    memcpy(&retcode, native + 32, 4);
                    memcpy(&out_sz, native + 36, 4);
                    if (!retcode && out_sz >= 8 && 40u + out_sz <= rhdr.size) {
                        for (uint32_t off = 0; off + 8 <= out_sz; off += 8) {
                            uint64_t val = 0;
                            memcpy(&val, native + 40 + off, 8);
                            if (val >= UINT64_C(0x100000000) && val < UINT64_C(0x7000000000)) {
                                uint64_t mapped = darwin_remap_host_pointer(task, darwin, val);
                                if (mapped != val) memcpy(native + 40 + off, &mapped, 8);
                            }
                        }
                    }
                    if (!retcode && ool_out_guest && ool_out_size >= 8 && ool_out_size <= 65536) {
                        uint8_t *host_out = guest_memory_data(task->process->memory, ool_out_guest);
                        for (uint64_t off = 0; off + 8 <= ool_out_size; off += 8) {
                            uint64_t val = 0;
                            memcpy(&val, host_out + off, 8);
                            if (val >= UINT64_C(0x100000000) && val < UINT64_C(0x7000000000)) {
                                uint64_t mapped = darwin_remap_host_pointer(task, darwin, val);
                                if (mapped != val) memcpy(host_out + off, &mapped, 8);
                            }
                        }
                    }
                }
            }
            // The host notification table is outside the guest's POSIX shm
            // namespace. Keep the live server token and use libnotify's
            // plain check path, without mapping any host-wide state.
            if ((service_flags & DARWIN_SERVICE_FLAG_NOTIFY) && id == 1012) {
                DarwinNotifyCheckReply check;
                memcpy(&check, native, sizeof(check));
                if (check.header.id == 1112 && check.header.size == sizeof(check) &&
                    !(check.header.bits & 0x80000000u) && !check.result && !check.status && check.shm_size > 0) {
                    check.shm_size = check.slot = -1;
                    memcpy(native, &check, sizeof(check));
                }
            }
            result = darwin_service_reply(task, darwin, service_flags, native, reply_name, address, capacity);
            darwin->service_discard(native);
            if (!result) {
                DarwinPort *rp = darwin_port(&task->process->darwin, reply_name);
                if (rp) ++rp->sequence;
            }
        }
    }
    for (size_t i = 0; i < sizeof(copies) / sizeof(copies[0]); ++i) {
        if (copies[i].connection) darwin->service_connection_cancel(copies[i].connection);
        if (copies[i].temporary_right) darwin->service_release(copies[i].temporary_right);
        for (uint32_t n = 0; n < copies[i].array_count; ++n)
            if (copies[i].array_rights[n]) darwin->service_release(copies[i].array_rights[n]);
        free(copies[i].array_rights);
        free(copies[i].bytes);
    }
    free(native);
    return result;
}

static int darwin_task_policy(KernelTask *task, const DarwinPort *target, uint64_t address, uint32_t local,
                              uint32_t sent, uint32_t capacity, uint32_t id) {
    enum { TASK_POLICY_SET = 3420, TASK_CATEGORY_POLICY = 1, TASK_SUPPRESSION_POLICY = 3,
           TASK_BASE_QOS_POLICY = 8, QOS_COUNT = 2, MAX_WORDS = 16,
           FOREGROUND = 1, BACKGROUND = 2, DEFAULT_APP = 7 };
    typedef struct {
        DarwinMachHeader header;
        uint8_t ndr[8];
        uint32_t flavor, count;
        uint32_t info[MAX_WORDS];
    } PolicyRequest;
    typedef struct {
        DarwinMachHeader header;
        uint8_t ndr[8];
        int32_t result;
        uint32_t count;
        // The default flag and two trailer words immediately follow count words.
        uint32_t words[MAX_WORDS + 3];
    } PolicyReply;
    const GuestMemory *memory = task->process->memory;
    const int set = id == TASK_POLICY_SET;
    const size_t prefix = offsetof(PolicyRequest, info);
    if (sent < prefix || capacity < sizeof(DarwinMachStatusReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    PolicyRequest request = {0};
    if (guest_copy_in(memory, address, &request, prefix)) return DARWIN_KERN_INVALID_ADDRESS;
    size_t info_bytes = set ? (uint64_t)request.count * sizeof(uint32_t) : sizeof(uint32_t);
    if (info_bytes != sent - prefix) return DARWIN_KERN_INVALID_ARGUMENT;
    const int category = request.flavor == TASK_CATEGORY_POLICY;
    const int suppression = request.flavor == TASK_SUPPRESSION_POLICY;
    unsigned required = category ? 1 : suppression ? MAX_WORDS : QOS_COUNT;
    int result = DARWIN_KERN_SUCCESS;
    if ((!category && !suppression && request.flavor != TASK_BASE_QOS_POLICY) || request.count < required ||
        (set && request.count > MAX_WORDS))
        result = DARWIN_KERN_INVALID_ARGUMENT;
    if (!result && guest_copy_in(memory, address + prefix, request.info,
                                 (set ? required : 1) * sizeof(uint32_t)))
        return DARWIN_KERN_INVALID_ADDRESS;
    if (set && !result && category) {
        uint32_t role = request.info[0];
        if (role != FOREGROUND && role != BACKGROUND && role != DEFAULT_APP)
            result = DARWIN_KERN_INVALID_ARGUMENT;
    } else if (set && !result) {
        const uint32_t tag[QOS_COUNT] = {0xff0000, 0xfe0000};
        const unsigned suppression_tier[QOS_COUNT] = {2, 6};
        for (size_t i = 0; i < QOS_COUNT; ++i) {
            uint32_t tier = request.info[suppression ? suppression_tier[i] : i];
            if (tier && (tier <= tag[i] || tier > tag[i] + 6)) result = DARWIN_KERN_INVALID_ARGUMENT;
        }
    }
    KernelDarwinTaskPolicy policy = {0};
    if (target && (!target->task_policy_version || !target->watch_identity || target->watch_pid <= 0 ||
                   (!category && !suppression)))
        result = DARWIN_KERN_INVALID_ARGUMENT;
    if (!result && (category || suppression)) {
        if (set && category) policy.role = request.info[0];
        if (set && suppression) {
            // CPU limit, suspend hint and reserved words read back as zero.
            uint32_t *v = request.info;
            policy = (KernelDarwinTaskPolicy){.suppression = {
                !!v[0], !!v[1], v[2], !!v[3], 0, 0, v[6], !!v[7], !!v[8]}};
        }
        KernelProcessTable *table = kernel_cred_table(task->process);
        if (table) {
            if (kernel_ptable_darwin_task_policy(table, task->process->pid, target ? target->watch_pid : 0,
                    target ? target->watch_identity : 0, target ? target->task_policy_version : 0,
                    suppression, set, &policy))
                result = DARWIN_KERN_INVALID_ARGUMENT;
        } else if (target) result = DARWIN_KERN_INVALID_ARGUMENT;
        else {
            KernelDarwinTaskPolicy *stored = &task->process->darwin.local_policy;
            if (!set) policy = *stored;
            else if (category) stored->role = policy.role;
            else memcpy(stored->suppression, policy.suppression, sizeof(policy.suppression));
        }
    }
    DarwinMachHeader header = {.bits = 18u << 8, .local_port = local, .id = (int32_t)id + 100};
    if (set || result) {
        header.size = offsetof(DarwinMachStatusReply, trailer_type);
        DarwinMachStatusReply reply = {.header = header, .ndr = {[4] = 1}, .result = result, .trailer_size = 8};
        if (guest_copy_out(memory, address, &reply, sizeof(reply))) return DARWIN_KERN_INVALID_ADDRESS;
        if (!result && request.flavor == TASK_BASE_QOS_POLICY)
            memcpy(task->process->darwin_task_qos, request.info, sizeof(task->process->darwin_task_qos));
    } else {
        // Darwin preserves a larger category output count, up to the MIG array limit.
        unsigned count = category ? (request.count < MAX_WORDS ? request.count : MAX_WORDS) : required;
        header.size = offsetof(PolicyReply, words) + (count + 1) * sizeof(uint32_t);
        size_t bytes = header.size + 8;
        if (capacity < bytes) return DARWIN_KERN_INVALID_ARGUMENT;
        PolicyReply reply = {.header = header, .ndr = {[4] = 1}, .count = count};
        reply.words[count] = request.info[0] != 0;
        reply.words[count + 2] = 8;
        if (!reply.words[count]) {
            if (category) reply.words[0] = policy.role;
            else if (suppression)
                memcpy(reply.words, policy.suppression, sizeof(policy.suppression));
            else memcpy(reply.words, task->process->darwin_task_qos, sizeof(task->process->darwin_task_qos));
        }
        if (guest_copy_out(memory, address, &reply, bytes)) return DARWIN_KERN_INVALID_ADDRESS;
    }
    return DARWIN_KERN_SUCCESS;
}

static int darwin_thread_policy(KernelTask *task, uint64_t address, uint32_t local,
                                uint32_t sent, uint32_t capacity, uint32_t id) {
    enum {
        THREAD_POLICY_SET = 3617,
        THREAD_EXTENDED_POLICY = 1,
        THREAD_TIME_CONSTRAINT_POLICY = 2,
        THREAD_PRECEDENCE_POLICY = 3,
        THREAD_AFFINITY_POLICY = 4,
        THREAD_BACKGROUND_POLICY = 5,
        THREAD_LATENCY_QOS_POLICY = 7,
        THREAD_THROUGHPUT_QOS_POLICY = 8,
        MAX_WORDS = 16,
    };
    typedef struct {
        DarwinMachHeader header;
        uint8_t ndr[8];
        uint32_t flavor, count;
        uint32_t info[MAX_WORDS];
    } PolicyRequest;
    typedef struct {
        DarwinMachHeader header;
        uint8_t ndr[8];
        int32_t result;
        uint32_t count;
        uint32_t words[MAX_WORDS + 3];
    } PolicyReply;
    const GuestMemory *memory = task->process->memory;
    const int set = id == THREAD_POLICY_SET;
    const size_t prefix = offsetof(PolicyRequest, info);
    if (sent < prefix || capacity < sizeof(DarwinMachStatusReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    PolicyRequest request = {0};
    if (guest_copy_in(memory, address, &request, prefix)) return DARWIN_KERN_INVALID_ADDRESS;
    size_t info_bytes = set ? (uint64_t)request.count * sizeof(uint32_t) : sizeof(uint32_t);
    if (info_bytes != sent - prefix) return DARWIN_KERN_INVALID_ARGUMENT;
    unsigned required = 0;
    switch (request.flavor) {
    case THREAD_EXTENDED_POLICY:
    case THREAD_PRECEDENCE_POLICY:
    case THREAD_AFFINITY_POLICY:
    case THREAD_BACKGROUND_POLICY:
    case THREAD_LATENCY_QOS_POLICY:
    case THREAD_THROUGHPUT_QOS_POLICY:
        required = 1;
        break;
    case THREAD_TIME_CONSTRAINT_POLICY:
        required = 4;
        break;
    default:
        break;
    }
    int result = DARWIN_KERN_SUCCESS;
    if (!required || request.count < required || (set && request.count > MAX_WORDS))
        result = DARWIN_KERN_INVALID_ARGUMENT;
    if (!result && guest_copy_in(memory, address + prefix, request.info,
                                 (set ? required : 1) * sizeof(uint32_t)))
        return DARWIN_KERN_INVALID_ADDRESS;
    DarwinMachHeader header = {.bits = 18u << 8, .local_port = local, .id = (int32_t)id + 100};
    if (set || result) {
        header.size = offsetof(DarwinMachStatusReply, trailer_type);
        DarwinMachStatusReply reply = {.header = header, .ndr = {[4] = 1}, .result = result, .trailer_size = 8};
        if (guest_copy_out(memory, address, &reply, sizeof(reply))) return DARWIN_KERN_INVALID_ADDRESS;
    } else {
        unsigned count = required;
        header.size = offsetof(PolicyReply, words) + (count + 1) * sizeof(uint32_t);
        size_t bytes = header.size + 8;
        if (capacity < bytes) return DARWIN_KERN_INVALID_ARGUMENT;
        PolicyReply reply = {.header = header, .ndr = {[4] = 1}, .count = count};
        if (request.flavor == THREAD_EXTENDED_POLICY) reply.words[0] = 1; // timeshare = TRUE
        reply.words[count] = request.info[0] != 0;
        reply.words[count + 2] = 8;
        if (guest_copy_out(memory, address, &reply, bytes)) return DARWIN_KERN_INVALID_ADDRESS;
    }
    return DARWIN_KERN_SUCCESS;
}

enum { IO_MAIN, IO_ITERATOR, IO_REGISTRY_ROOT, IO_PLATFORM, IO_RESOURCES, IO_SURFACE_ROOT,
       IO_ARM_IO, IO_DISPLAY_CONTROLLER, IO_FRAMEBUFFER, IO_POINTER, IO_KEYBOARD, IO_HID_SYSTEM, IO_ACCELERATOR,
       IO_DIAGNOSTIC_DATA, IO_PM_ROOT_DOMAIN, IO_NVRAM, IO_POWER_SOURCE, IO_SMC,
       IO_NET_CONTROLLER, IO_NET_INTERFACE, IO_BACKLIGHT, IO_ALS, IO_VIRTIO_SOUND,
       IO_STORAGE_DEVICE, IO_MEDIA, IO_USB_CONTROLLER, IO_BLUETOOTH, IO_MEDIA_KEYS, IO_WATCHDOG, IO_CHOSEN,
       IO_MANIFEST_PROPS, IO_LIFS, IO_APFS_CONTAINER, IO_APPLE_KEYSTORE, IO_APPLE_CREDENTIAL_MANAGER,
       IO_CHOSEN_ASMB, IO_PRODUCT, IO_BOOT_POLICY, IO_ENDPOINT_SECURITY,
       IO_REGISTRY_END, IO_CLOSED_CLIENT = IO_REGISTRY_END,
       IO_HID_CLIENT, IO_HID_OPEN_CLIENT, IO_HID_KBD_CLIENT, IO_HID_KBD_OPEN_CLIENT,
       IO_HID_EVENT_POINTER_CLIENT, IO_HID_EVENT_KBD_CLIENT, IO_HID_EVENT_CONSUMER_CLIENT,
       IO_HID_SYSTEM_CLIENT, IO_PM_ROOT_DOMAIN_CLIENT, IO_ACCELERATOR_CLIENT, IO_SMC_CLIENT,
       IO_BACKLIGHT_CLIENT, IO_VIRTIO_SOUND_CLIENT, IO_WATCHDOG_CLIENT, IO_REGISTRY_ITERATOR,
       IO_SURFACE_CLIENT, IO_LIFS_CLIENT, IO_FRAMEBUFFER_CLIENT, IO_APFS_CLIENT,
       IO_APPLE_KEYSTORE_CLIENT, IO_APPLE_CREDENTIAL_MANAGER_CLIENT, IO_BOOT_POLICY_CLIENT,
       IO_ENDPOINT_SECURITY_CLIENT };
enum { IO_SERVICE_PLANE, IO_DEVICE_TREE_PLANE, IO_POWER_PLANE, IO_PLANE_COUNT };

_Static_assert(IO_REGISTRY_END < 64, "registry entries fit in the iterator mask");
#define IO_ENTRY_BIT(entry) (UINT64_C(1) << (entry))

static unsigned darwin_iokit_first_entry(uint64_t matches) {
    for (unsigned i = IO_REGISTRY_ROOT; i < IO_REGISTRY_END; ++i)
        if (matches & IO_ENTRY_BIT(i)) return i;
    return 0;
}

typedef struct {
    const char *path;
    uint64_t children, parents;
} DarwinRegistryPlaneEntry;

typedef struct {
    const char *name, *class, *superclass;
    DarwinRegistryPlaneEntry planes[IO_PLANE_COUNT];
    const DarwinIOProperty *properties;
    size_t property_count;
    DarwinDevicePropertyTable (*properties_fn)(void);
    const DarwinIOProperty *(*find_property_fn)(const KernelDarwinDevices *dev, const char *key,
                                                DarwinIOProperty *storage);
    int (*conforms_fn)(const char *class_name);
} DarwinRegistryEntry;

static const DarwinIOProperty darwin_lifs_properties[] = {
    {"IOClass", "com_apple_filesystems_lifs", DARWIN_IO_PROPERTY_STRING, sizeof("com_apple_filesystems_lifs") - 1},
    {"IOProviderClass", "IOResources", DARWIN_IO_PROPERTY_STRING, sizeof("IOResources") - 1},
    {"IOUserClientClass", "AppleLIFSUserClient", DARWIN_IO_PROPERTY_STRING, sizeof("AppleLIFSUserClient") - 1},
    {"CFBundleIdentifier", "com.apple.filesystems.lifs", DARWIN_IO_PROPERTY_STRING, sizeof("com.apple.filesystems.lifs") - 1},
};

static const DarwinIOProperty darwin_io_resources_properties[] = {
    {"IOKit", "IOService", DARWIN_IO_PROPERTY_STRING, sizeof("IOService") - 1},
};

static const DarwinIOProperty darwin_vp_keystore_properties[] = {
    {"IOClass", "AppleKeyStore", DARWIN_IO_PROPERTY_STRING, sizeof("AppleKeyStore") - 1},
    {"IOProviderClass", "IOResources", DARWIN_IO_PROPERTY_STRING, sizeof("IOResources") - 1},
    {"IOResourceMatch", "IOKit", DARWIN_IO_PROPERTY_STRING, sizeof("IOKit") - 1},
    {"IOUserClientClass", "AppleKeyStoreUserClient", DARWIN_IO_PROPERTY_STRING,
     sizeof("AppleKeyStoreUserClient") - 1},
    {"CFBundleIdentifier", "com.apple.driver.AppleVPKeyStore", DARWIN_IO_PROPERTY_STRING,
     sizeof("com.apple.driver.AppleVPKeyStore") - 1},
};

static const DarwinIOProperty darwin_vp_credential_properties[] = {
    {"IOClass", "AppleCredentialManager", DARWIN_IO_PROPERTY_STRING,
     sizeof("AppleCredentialManager") - 1},
    {"IOProviderClass", "IOResources", DARWIN_IO_PROPERTY_STRING, sizeof("IOResources") - 1},
    {"IOUserClientClass", "AppleCredentialManagerUserClient", DARWIN_IO_PROPERTY_STRING,
     sizeof("AppleCredentialManagerUserClient") - 1},
    {"CFBundleIdentifier", "com.apple.driver.AppleVPCredentialManager", DARWIN_IO_PROPERTY_STRING,
     sizeof("com.apple.driver.AppleVPCredentialManager") - 1},
};

static const DarwinIOProperty darwin_endpoint_security_properties[] = {
    {"IOClass", "EndpointSecurityDriver", DARWIN_IO_PROPERTY_STRING, sizeof("EndpointSecurityDriver") - 1},
    {"IOProviderClass", "IOResources", DARWIN_IO_PROPERTY_STRING, sizeof("IOResources") - 1},
    {"IOResourceMatch", "IOKit", DARWIN_IO_PROPERTY_STRING, sizeof("IOKit") - 1},
    {"IOMatchCategory", "EndpointSecurityDriver", DARWIN_IO_PROPERTY_STRING, sizeof("EndpointSecurityDriver") - 1},
    {"IOUserClientClass", "EndpointSecurityDriverClient", DARWIN_IO_PROPERTY_STRING,
     sizeof("EndpointSecurityDriverClient") - 1},
    {"CFBundleIdentifier", "com.apple.iokit.EndpointSecurity", DARWIN_IO_PROPERTY_STRING,
     sizeof("com.apple.iokit.EndpointSecurity") - 1},
};

static const uint32_t darwin_io_canvas_width = DARWIN_FRAMEBUFFER_WIDTH;
static const uint32_t darwin_io_canvas_height = DARWIN_FRAMEBUFFER_HEIGHT;
static const DarwinIOProperty darwin_io_display_properties[] = {
    {"device_type", "display-subsystem", DARWIN_IO_PROPERTY_DATA, sizeof("display-subsystem")},
    {"canvas-width", &darwin_io_canvas_width, DARWIN_IO_PROPERTY_DATA, sizeof(darwin_io_canvas_width)},
    {"canvas-height", &darwin_io_canvas_height, DARWIN_IO_PROPERTY_DATA, sizeof(darwin_io_canvas_height)},
};

static const uint64_t darwin_io_fb_refresh = 60;
static const uint64_t darwin_io_fb_layers = 1;
static const DarwinIOProperty darwin_io_framebuffer_properties[] = {
    {"IOMFBDisplayRefresh", &darwin_io_fb_refresh, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_fb_refresh)},
    {"IOMFBNumLayers", &darwin_io_fb_layers, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_fb_layers)},
    {"IOMFBUUID", "00000000-0000-0000-0000-000000000001", DARWIN_IO_PROPERTY_STRING,
     sizeof("00000000-0000-0000-0000-000000000001") - 1},
    {"Transport", "DisplayPort", DARWIN_IO_PROPERTY_STRING, sizeof("DisplayPort") - 1},
};

// One input report contains three button bits, five padding bits, two absolute axes, and two scroll bytes (V/H).
static const uint8_t darwin_io_pointer_descriptor[] = {
    0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, // Generic Desktop, Mouse, application collection
    0x09, 0x01, 0xa1, 0x00,             // Pointer, physical collection
    0x05, 0x09, 0x19, 0x01, 0x29, 0x03, // Button usages 1 through 3
    0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x03, 0x81, 0x02,
    0x75, 0x05, 0x95, 0x01, 0x81, 0x01, // Padding to the first byte boundary
    0x05, 0x01, 0x09, 0x30, 0x09, 0x31, // Generic Desktop X and Y (absolute)
    0x15, 0x00, 0x26, 0xff, 0x7f, 0x75, 0x10, 0x95, 0x02, 0x81, 0x02,
    0x09, 0x38,                         // Generic Desktop Wheel (vertical)
    0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06,
    0x05, 0x0c, 0x0a, 0x38, 0x02,       // Consumer AC Pan (horizontal)
    0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06,
    0xc0, 0xc0,
};
static const uint64_t darwin_io_hid_usage_page = 1;
static const uint64_t darwin_io_ptr_usage = 2;
static const uint64_t darwin_io_kbd_usage = 6;
static const uint64_t darwin_io_hid_vendor = 0x1234;
static const uint64_t darwin_io_ptr_product_id = 1;
static const uint64_t darwin_io_kbd_product_id = 2;
static const uint64_t darwin_io_hid_builtin = 1;
static const uint64_t darwin_io_hid_ptr_resolution = 400u << 16;
static const uint64_t darwin_io_hid_ptr_buttons = 3;
static const uint64_t darwin_io_hid_report_interval = 8000;
static const uint64_t darwin_io_ptr_location_id = 0x100;
static const uint64_t darwin_io_kbd_location_id = 0x101;
static const DarwinIOProperty darwin_io_ptr_usage_pair[] = {
    {"DeviceUsagePage", &darwin_io_hid_usage_page, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_hid_usage_page)},
    {"DeviceUsage", &darwin_io_ptr_usage, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_ptr_usage)},
};
static const DarwinIOProperty darwin_io_ptr_usage_pairs[] = {
    {NULL, darwin_io_ptr_usage_pair, DARWIN_IO_PROPERTY_DICT, sizeof(darwin_io_ptr_usage_pair) / sizeof(DarwinIOProperty)},
};
static const DarwinIOProperty darwin_io_kbd_usage_pair[] = {
    {"DeviceUsagePage", &darwin_io_hid_usage_page, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_hid_usage_page)},
    {"DeviceUsage", &darwin_io_kbd_usage, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_kbd_usage)},
};
static const DarwinIOProperty darwin_io_kbd_usage_pairs[] = {
    {NULL, darwin_io_kbd_usage_pair, DARWIN_IO_PROPERTY_DICT, sizeof(darwin_io_kbd_usage_pair) / sizeof(DarwinIOProperty)},
};
static const DarwinIOProperty darwin_io_hid_plugin_types[] = {
    {"0B842ADD-C395-4352-95F6-6585EB515623", "IOHIDFamily.kext/Contents/PlugIns/IOHIDLib.plugin",
     DARWIN_IO_PROPERTY_STRING, sizeof("IOHIDFamily.kext/Contents/PlugIns/IOHIDLib.plugin") - 1},
    {"7DDEECA8-A7B4-11DA-8A0E-0014519758EF", "IOHIDFamily.kext/Contents/PlugIns/IOHIDLib.plugin",
     DARWIN_IO_PROPERTY_STRING, sizeof("IOHIDFamily.kext/Contents/PlugIns/IOHIDLib.plugin") - 1},
    {"FA12FA38-6F1A-11D4-BA0C-0005028F18D5", "IOHIDFamily.kext/Contents/PlugIns/IOHIDLib.plugin",
     DARWIN_IO_PROPERTY_STRING, sizeof("IOHIDFamily.kext/Contents/PlugIns/IOHIDLib.plugin") - 1},
};
static const DarwinIOProperty darwin_io_pointer_properties[] = {
    {"IOClass", "VMIAAbsolutePointer", DARWIN_IO_PROPERTY_STRING, sizeof("VMIAAbsolutePointer") - 1},
    {"IOProviderClass", "IOHIDDevice", DARWIN_IO_PROPERTY_STRING, sizeof("IOHIDDevice") - 1},
    {"LocationID", &darwin_io_ptr_location_id, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_ptr_location_id)},
    {"HIDPointerAccelerationType", "HIDMouseAcceleration", DARWIN_IO_PROPERTY_STRING, sizeof("HIDMouseAcceleration") - 1},
    {"HIDScrollAccelerationType", "HIDTrackpadScrollAcceleration", DARWIN_IO_PROPERTY_STRING, sizeof("HIDTrackpadScrollAcceleration") - 1},
    {"SupportsGestureScrolling", &darwin_io_hid_builtin, DARWIN_IO_PROPERTY_BOOL, 0},
    {"TrackpadScroll", &darwin_io_hid_builtin, DARWIN_IO_PROPERTY_BOOL, 0},
    {"TrackpadMomentumScroll", &darwin_io_hid_builtin, DARWIN_IO_PROPERTY_BOOL, 0},
    {"TrackpadPinch", &darwin_io_hid_builtin, DARWIN_IO_PROPERTY_BOOL, 0},
    {"TrackpadRotate", &darwin_io_hid_builtin, DARWIN_IO_PROPERTY_BOOL, 0},
    {"ReportDescriptor", darwin_io_pointer_descriptor, DARWIN_IO_PROPERTY_DATA, sizeof(darwin_io_pointer_descriptor)},
    {"PrimaryUsagePage", &darwin_io_hid_usage_page, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_hid_usage_page)},
    {"PrimaryUsage", &darwin_io_ptr_usage, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_ptr_usage)},
    {"VendorID", &darwin_io_hid_vendor, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_hid_vendor)},
    {"ProductID", &darwin_io_ptr_product_id, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_ptr_product_id)},
    {"Built-In", &darwin_io_hid_builtin, DARWIN_IO_PROPERTY_BOOL, 0},
    {"Transport", "Virtual", DARWIN_IO_PROPERTY_STRING, sizeof("Virtual") - 1},
    {"Product", "VMIAAbsolutePointer", DARWIN_IO_PROPERTY_STRING, sizeof("VMIAAbsolutePointer") - 1},
    {"HIDServiceSupport", &darwin_io_hid_builtin, DARWIN_IO_PROPERTY_BOOL, 0},
    {"HIDPointerResolution", &darwin_io_hid_ptr_resolution, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_hid_ptr_resolution)},
    {"HIDPointerButtonCount", &darwin_io_hid_ptr_buttons, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_hid_ptr_buttons)},
    {"ReportInterval", &darwin_io_hid_report_interval, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_hid_report_interval)},
    {"DeviceUsagePairs", darwin_io_ptr_usage_pairs, DARWIN_IO_PROPERTY_ARRAY,
     sizeof(darwin_io_ptr_usage_pairs) / sizeof(DarwinIOProperty)},
    {"IOUserClientClass", "IOHIDEventServiceUserClient", DARWIN_IO_PROPERTY_STRING,
     sizeof("IOHIDEventServiceUserClient") - 1},
    {"IOCFPlugInTypes", darwin_io_hid_plugin_types, DARWIN_IO_PROPERTY_DICT,
     sizeof(darwin_io_hid_plugin_types) / sizeof(DarwinIOProperty)},
};
// Standard 8-byte USB HID Boot Keyboard report: 1 modifier byte, 1 reserved byte, 6 key usage bytes.
static const uint8_t darwin_io_keyboard_descriptor[] = {
    0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, // Generic Desktop, Keyboard, application collection
    0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, // Keyboard LeftControl..RightGUI
    0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
    0x75, 0x08, 0x95, 0x01, 0x81, 0x01, // Reserved byte
    0x05, 0x07, 0x19, 0x00, 0x29, 0x65, // 6 keycodes (0x00..0x65)
    0x15, 0x00, 0x25, 0x65, 0x75, 0x08, 0x95, 0x06, 0x81, 0x00,
    0xc0,
};
static const DarwinIOProperty darwin_io_keyboard_properties[] = {
    {"IOClass", "VMIAKeyboard", DARWIN_IO_PROPERTY_STRING, sizeof("VMIAKeyboard") - 1},
    {"IOProviderClass", "IOHIDDevice", DARWIN_IO_PROPERTY_STRING, sizeof("IOHIDDevice") - 1},
    {"LocationID", &darwin_io_kbd_location_id, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_kbd_location_id)},
    {"ReportDescriptor", darwin_io_keyboard_descriptor, DARWIN_IO_PROPERTY_DATA, sizeof(darwin_io_keyboard_descriptor)},
    {"PrimaryUsagePage", &darwin_io_hid_usage_page, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_hid_usage_page)},
    {"PrimaryUsage", &darwin_io_kbd_usage, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_kbd_usage)},
    {"VendorID", &darwin_io_hid_vendor, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_hid_vendor)},
    {"ProductID", &darwin_io_kbd_product_id, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_kbd_product_id)},
    {"Built-In", &darwin_io_hid_builtin, DARWIN_IO_PROPERTY_BOOL, 0},
    {"Transport", "Virtual", DARWIN_IO_PROPERTY_STRING, sizeof("Virtual") - 1},
    {"Product", "VMIAKeyboard", DARWIN_IO_PROPERTY_STRING, sizeof("VMIAKeyboard") - 1},
    {"HIDServiceSupport", &darwin_io_hid_builtin, DARWIN_IO_PROPERTY_BOOL, 0},
    {"ReportInterval", &darwin_io_hid_report_interval, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_hid_report_interval)},
    {"DeviceUsagePairs", darwin_io_kbd_usage_pairs, DARWIN_IO_PROPERTY_ARRAY,
     sizeof(darwin_io_kbd_usage_pairs) / sizeof(DarwinIOProperty)},
    {"IOUserClientClass", "IOHIDEventServiceUserClient", DARWIN_IO_PROPERTY_STRING,
     sizeof("IOHIDEventServiceUserClient") - 1},
    {"IOCFPlugInTypes", darwin_io_hid_plugin_types, DARWIN_IO_PROPERTY_DICT,
     sizeof(darwin_io_hid_plugin_types) / sizeof(DarwinIOProperty)},
};

static const uint64_t darwin_io_gpu_core_count = 8;
static const uint64_t darwin_io_gpu_true = 1;
static const uint8_t darwin_io_gpu_vendor_id[4] = {0x6b, 0x10, 0x00, 0x00};
static const DarwinIOProperty darwin_io_accelerator_properties[] = {
    {"IOClass", "VMIAAccelerator", DARWIN_IO_PROPERTY_STRING, sizeof("VMIAAccelerator") - 1},
    {"IOMatchCategory", "IOAccelerator", DARWIN_IO_PROPERTY_STRING, sizeof("IOAccelerator") - 1},
    {"MetalPluginName", "VMIAMetal", DARWIN_IO_PROPERTY_STRING, sizeof("VMIAMetal") - 1},
    {"MetalPluginClassName", "VMIAMetalDevice", DARWIN_IO_PROPERTY_STRING, sizeof("VMIAMetalDevice") - 1},
    {"model", "Apple VMIA Virtual GPU", DARWIN_IO_PROPERTY_STRING, sizeof("Apple VMIA Virtual GPU") - 1},
    {"gpu-core-count", &darwin_io_gpu_core_count, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_gpu_core_count)},
    {"vendor-id", darwin_io_gpu_vendor_id, DARWIN_IO_PROPERTY_DATA, sizeof(darwin_io_gpu_vendor_id)},
    {"CommandSubmissionEnabled", &darwin_io_gpu_true, DARWIN_IO_PROPERTY_BOOL, 0},
    {"IOMatchedAtBoot", &darwin_io_gpu_true, DARWIN_IO_PROPERTY_BOOL, 0},
};

// This describes the VMIA registry. Driver objects and per-host presentation are separate.
static const DarwinRegistryEntry darwin_io_registry[] = {
    [IO_REGISTRY_ROOT] = {.name = "Root", .class = "IORegistryEntry",
                          .planes = {{.children = IO_ENTRY_BIT(IO_PLATFORM)}, {.children = IO_ENTRY_BIT(IO_PLATFORM)}}},
    [IO_PLATFORM] = {
        .name = DARWIN_PLATFORM_TARGET, .class = "IOPlatformExpertDevice",
        .planes = {{"IOService:/",
                    IO_ENTRY_BIT(IO_RESOURCES) | IO_ENTRY_BIT(IO_ARM_IO) | IO_ENTRY_BIT(IO_POINTER) | IO_ENTRY_BIT(IO_KEYBOARD) |
                    IO_ENTRY_BIT(IO_ACCELERATOR) | IO_ENTRY_BIT(IO_PM_ROOT_DOMAIN) | IO_ENTRY_BIT(IO_NVRAM) |
                    IO_ENTRY_BIT(IO_SMC) | IO_ENTRY_BIT(IO_NET_CONTROLLER) | IO_ENTRY_BIT(IO_ALS) | IO_ENTRY_BIT(IO_VIRTIO_SOUND) |
                    IO_ENTRY_BIT(IO_STORAGE_DEVICE) | IO_ENTRY_BIT(IO_USB_CONTROLLER) | IO_ENTRY_BIT(IO_BLUETOOTH) | IO_ENTRY_BIT(IO_MEDIA_KEYS) | IO_ENTRY_BIT(IO_WATCHDOG),
                    IO_ENTRY_BIT(IO_REGISTRY_ROOT)},
                   {"IODeviceTree:/", IO_ENTRY_BIT(IO_ARM_IO) | IO_ENTRY_BIT(IO_NVRAM) | IO_ENTRY_BIT(IO_CHOSEN) | IO_ENTRY_BIT(IO_PRODUCT), IO_ENTRY_BIT(IO_REGISTRY_ROOT)}},
        .properties_fn = darwin_device_platform_properties,
    },
    [IO_RESOURCES] = {
        .name = "IOResources", .class = "IOResources",
        .planes = {{"IOService:/IOResources", IO_ENTRY_BIT(IO_SURFACE_ROOT) | IO_ENTRY_BIT(IO_HID_SYSTEM) |
                    IO_ENTRY_BIT(IO_LIFS) | IO_ENTRY_BIT(IO_APPLE_KEYSTORE) |
                    IO_ENTRY_BIT(IO_APPLE_CREDENTIAL_MANAGER) | IO_ENTRY_BIT(IO_BOOT_POLICY) |
                    IO_ENTRY_BIT(IO_ENDPOINT_SECURITY), IO_ENTRY_BIT(IO_PLATFORM)}},
        .properties = darwin_io_resources_properties,
        .property_count = sizeof(darwin_io_resources_properties) / sizeof(DarwinIOProperty),
    },
    [IO_LIFS] = {
        .name = "com_apple_filesystems_lifs", .class = "com_apple_filesystems_lifs",
        .planes = {{"IOService:/IOResources/com_apple_filesystems_lifs", 0, IO_ENTRY_BIT(IO_RESOURCES)}},
        .properties = darwin_lifs_properties,
        .property_count = sizeof(darwin_lifs_properties) / sizeof(darwin_lifs_properties[0]),
    },
    [IO_APPLE_KEYSTORE] = {
        .name = "AppleKeyStore", .class = "AppleKeyStore",
        .planes = {{"IOService:/IOResources/AppleKeyStore", 0, IO_ENTRY_BIT(IO_RESOURCES)}},
        .properties = darwin_vp_keystore_properties,
        .property_count = sizeof(darwin_vp_keystore_properties) / sizeof(darwin_vp_keystore_properties[0]),
    },
    [IO_APPLE_CREDENTIAL_MANAGER] = {
        .name = "AppleCredentialManager", .class = "AppleCredentialManager",
        .planes = {{"IOService:/IOResources/AppleCredentialManager", 0, IO_ENTRY_BIT(IO_RESOURCES)}},
        .properties = darwin_vp_credential_properties,
        .property_count = sizeof(darwin_vp_credential_properties) / sizeof(darwin_vp_credential_properties[0]),
    },
    [IO_ENDPOINT_SECURITY] = {
        .name = "EndpointSecurityDriver", .class = "EndpointSecurityDriver", .superclass = "IOService",
        .planes = {{"IOService:/IOResources/EndpointSecurityDriver", 0, IO_ENTRY_BIT(IO_RESOURCES)}},
        .properties = darwin_endpoint_security_properties,
        .property_count = sizeof(darwin_endpoint_security_properties) / sizeof(darwin_endpoint_security_properties[0]),
    },
    [IO_SURFACE_ROOT] = {
        .name = "IOSurfaceRoot", .class = "IOSurfaceRoot",
        .planes = {{"IOService:/IOResources/IOSurfaceRoot", 0, IO_ENTRY_BIT(IO_RESOURCES)}},
    },
    [IO_ARM_IO] = {
        .name = "arm-io", .class = "IOPlatformDevice",
        .planes = {{"IOService:/arm-io", IO_ENTRY_BIT(IO_DISPLAY_CONTROLLER), IO_ENTRY_BIT(IO_PLATFORM)},
                   {"IODeviceTree:/arm-io", IO_ENTRY_BIT(IO_DISPLAY_CONTROLLER) | IO_ENTRY_BIT(IO_SMC) | IO_ENTRY_BIT(IO_BACKLIGHT) | IO_ENTRY_BIT(IO_WATCHDOG), IO_ENTRY_BIT(IO_PLATFORM)}},
    },
    [IO_DISPLAY_CONTROLLER] = {
        .name = "display", .class = "IOPlatformDevice",
        .planes = {{"IOService:/arm-io/display", IO_ENTRY_BIT(IO_FRAMEBUFFER) | IO_ENTRY_BIT(IO_BACKLIGHT), IO_ENTRY_BIT(IO_ARM_IO)},
                   {"IODeviceTree:/arm-io/display", 0, IO_ENTRY_BIT(IO_ARM_IO)}},
        .properties = darwin_io_display_properties,
        .property_count = sizeof(darwin_io_display_properties) / sizeof(DarwinIOProperty),
    },
    [IO_FRAMEBUFFER] = {
        .name = "VMIAFramebuffer", .class = "VMIAFramebuffer", .superclass = "IOMobileFramebuffer",
        .planes = {{"IOService:/arm-io/display/VMIAFramebuffer", 0, IO_ENTRY_BIT(IO_DISPLAY_CONTROLLER)}},
        .properties = darwin_io_framebuffer_properties,
        .property_count = sizeof(darwin_io_framebuffer_properties) / sizeof(DarwinIOProperty),
    },
    [IO_POINTER] = {
        .name = "VMIAAbsolutePointer", .class = "VMIAAbsolutePointer", .superclass = "IOHIDDevice",
        .planes = {{"IOService:/VMIAAbsolutePointer", 0, IO_ENTRY_BIT(IO_PLATFORM)}},
        .properties = darwin_io_pointer_properties,
        .property_count = sizeof(darwin_io_pointer_properties) / sizeof(DarwinIOProperty),
    },
    [IO_KEYBOARD] = {
        .name = "VMIAKeyboard", .class = "VMIAKeyboard", .superclass = "IOHIDDevice",
        .planes = {{"IOService:/VMIAKeyboard", 0, IO_ENTRY_BIT(IO_PLATFORM)}},
        .properties = darwin_io_keyboard_properties,
        .property_count = sizeof(darwin_io_keyboard_properties) / sizeof(DarwinIOProperty),
    },
    [IO_HID_SYSTEM] = {
        .name = "IOHIDSystem", .class = "IOHIDSystem",
        .planes = {{"IOService:/IOResources/IOHIDSystem", 0, IO_ENTRY_BIT(IO_RESOURCES)}},
    },
    [IO_ACCELERATOR] = {
        .name = "IOAccelVMIA", .class = "IOAccelVMIA", .superclass = "IOAccelerator",
        .planes = {{"IOService:/IOAccelerator", 0, IO_ENTRY_BIT(IO_PLATFORM)}},
        .properties = darwin_io_accelerator_properties,
        .property_count = sizeof(darwin_io_accelerator_properties) / sizeof(DarwinIOProperty),
    },
    [IO_DIAGNOSTIC_DATA] = {
        .name = "AppleDiagnosticDataAccessReadOnly", .class = "AppleDiagnosticDataAccessReadOnly",
        .planes = {{"IOService:/AppleDiagnosticDataAccessReadOnly", 0, IO_ENTRY_BIT(IO_PLATFORM)}},
    },
    [IO_PM_ROOT_DOMAIN] = {
        .name = "IOPMrootDomain", .class = "IOPMrootDomain", .superclass = "IOService",
        .planes = {
            [IO_SERVICE_PLANE] = {"IOService:/IOPMrootDomain", IO_ENTRY_BIT(IO_POWER_SOURCE), IO_ENTRY_BIT(IO_PLATFORM)},
            [IO_POWER_PLANE] = {"IOPower:/IOPowerConnection/IOPMrootDomain", IO_ENTRY_BIT(IO_POWER_SOURCE), IO_ENTRY_BIT(IO_PLATFORM)},
        },
    },
    [IO_NVRAM] = {
        .name = "options", .class = "IODTNVRAM", .superclass = "IONVRAMController",
        .planes = {
            [IO_SERVICE_PLANE] = {"IOService:/options", 0, IO_ENTRY_BIT(IO_PLATFORM)},
            [IO_DEVICE_TREE_PLANE] = {"IODeviceTree:/options", 0, IO_ENTRY_BIT(IO_PLATFORM)},
        },
        .properties_fn = darwin_device_nvram_properties,
        .find_property_fn = darwin_device_nvram_get,
        .conforms_fn = darwin_device_nvram_conforms,
    },
    [IO_POWER_SOURCE] = {
        .name = "AppleSmartBattery", .class = "AppleSmartBattery", .superclass = "IOPMPowerSource",
        .planes = {
            [IO_SERVICE_PLANE] = {"IOService:/IOPMrootDomain/AppleSmartBattery", 0, IO_ENTRY_BIT(IO_PM_ROOT_DOMAIN)},
            [IO_POWER_PLANE] = {"IOPower:/IOPowerConnection/IOPMrootDomain/AppleSmartBattery", 0, IO_ENTRY_BIT(IO_PM_ROOT_DOMAIN)},
        },
        .properties_fn = darwin_device_power_source_properties,
        .conforms_fn = darwin_device_power_source_conforms,
    },
    [IO_SMC] = {
        .name = "AppleSMC", .class = "AppleSMC", .superclass = "AppleSMCKeys",
        .planes = {
            [IO_SERVICE_PLANE] = {"IOService:/AppleSMC", 0, IO_ENTRY_BIT(IO_PLATFORM)},
            [IO_DEVICE_TREE_PLANE] = {"IODeviceTree:/arm-io/smc", 0, IO_ENTRY_BIT(IO_ARM_IO)},
        },
        .properties_fn = darwin_device_smc_properties,
        .conforms_fn = darwin_device_smc_conforms,
    },
    [IO_NET_CONTROLLER] = {
        .name = "VMIAEthernet", .class = "VMIAEthernetController", .superclass = "IOEthernetController",
        .planes = {
            [IO_SERVICE_PLANE] = {"IOService:/VMIAEthernet", IO_ENTRY_BIT(IO_NET_INTERFACE), IO_ENTRY_BIT(IO_PLATFORM)},
        },
        .properties_fn = darwin_device_net_controller_properties,
        .conforms_fn = darwin_device_net_controller_conforms,
    },
    [IO_NET_INTERFACE] = {
        .name = "en0", .class = "IOEthernetInterface", .superclass = "IONetworkInterface",
        .planes = {
            [IO_SERVICE_PLANE] = {"IOService:/VMIAEthernet/en0", 0, IO_ENTRY_BIT(IO_NET_CONTROLLER)},
        },
        .properties_fn = darwin_device_net_interface_properties,
        .conforms_fn = darwin_device_net_interface_conforms,
    },
    [IO_BACKLIGHT] = {
        .name = "AppleARMBacklight", .class = "AppleARMBacklight", .superclass = "IODisplayParameterHandler",
        .planes = {
            [IO_SERVICE_PLANE] = {"IOService:/arm-io/display/AppleARMBacklight", 0, IO_ENTRY_BIT(IO_DISPLAY_CONTROLLER)},
            [IO_DEVICE_TREE_PLANE] = {"IODeviceTree:/arm-io/backlight", 0, IO_ENTRY_BIT(IO_ARM_IO)},
        },
        .properties_fn = darwin_device_backlight_properties,
        .find_property_fn = darwin_device_backlight_get,
        .conforms_fn = darwin_device_backlight_conforms,
    },
    [IO_ALS] = {
        .name = "VMIAAmbientLightSensor", .class = "VMIAAmbientLightSensor", .superclass = "IOHIDDevice",
        .planes = {
            [IO_SERVICE_PLANE] = {"IOService:/VMIAAmbientLightSensor", 0, IO_ENTRY_BIT(IO_PLATFORM)},
        },
        .properties_fn = darwin_device_als_properties,
        .conforms_fn = darwin_device_als_conforms,
    },
    [IO_VIRTIO_SOUND] = {
        .name = "AppleVirtIOSound", .class = "AppleVirtIOSound", .superclass = "IOService",
        .planes = {
            [IO_SERVICE_PLANE] = {"IOService:/AppleVirtIOSound", 0, IO_ENTRY_BIT(IO_PLATFORM)},
        },
        .properties_fn = darwin_device_virtio_sound_properties,
        .conforms_fn = darwin_device_virtio_sound_conforms,
    },
    [IO_WATCHDOG] = {
        .name = "IOWatchdog", .class = "IOWatchdog", .superclass = "IOService",
        .planes = {
            [IO_SERVICE_PLANE] = {"IOService:/IOWatchdog", 0, IO_ENTRY_BIT(IO_PLATFORM)},
            [IO_DEVICE_TREE_PLANE] = {"IODeviceTree:/arm-io/wdt", 0, IO_ENTRY_BIT(IO_ARM_IO)},
        },
        .properties_fn = darwin_device_watchdog_properties,
        .conforms_fn = darwin_device_watchdog_conforms,
    },
    [IO_CHOSEN] = {
        .name = "chosen", .class = "IOService", .superclass = "IORegistryEntry",
        .planes = {
            [IO_DEVICE_TREE_PLANE] = {"IODeviceTree:/chosen",
                                      IO_ENTRY_BIT(IO_MANIFEST_PROPS) | IO_ENTRY_BIT(IO_CHOSEN_ASMB),
                                      IO_ENTRY_BIT(IO_PLATFORM)},
        },
        .properties_fn = darwin_device_chosen_properties,
        .conforms_fn = darwin_device_chosen_conforms,
    },
    [IO_MANIFEST_PROPS] = {
        .name = "manifest-properties", .class = "IOService", .superclass = "IORegistryEntry",
        .planes = {
            [IO_DEVICE_TREE_PLANE] = {"IODeviceTree:/chosen/manifest-properties", 0, IO_ENTRY_BIT(IO_CHOSEN)},
        },
        .properties_fn = darwin_device_manifest_properties,
        .conforms_fn = darwin_device_chosen_conforms,
    },
    [IO_CHOSEN_ASMB] = {
        .name = "asmb", .class = "IOService", .superclass = "IORegistryEntry",
        .planes = {
            [IO_DEVICE_TREE_PLANE] = {"IODeviceTree:/chosen/asmb", 0, IO_ENTRY_BIT(IO_CHOSEN)},
        },
        .properties_fn = darwin_device_asmb_properties,
        .conforms_fn = darwin_device_chosen_conforms,
    },
    [IO_PRODUCT] = {
        .name = "product", .class = "IOPlatformDevice", .superclass = "IOService",
        .planes = {
            [IO_DEVICE_TREE_PLANE] = {"IODeviceTree:/product", 0, IO_ENTRY_BIT(IO_PLATFORM)},
        },
        .properties_fn = darwin_device_product_properties,
        .conforms_fn = darwin_device_chosen_conforms,
    },
    [IO_STORAGE_DEVICE] = {
        .name = "VMIAVirtIOBlock", .class = "VMIAVirtIOBlock", .superclass = "IOBlockStorageDevice",
        .planes = {
            [IO_SERVICE_PLANE] = {"IOService:/VMIAVirtIOBlock", IO_ENTRY_BIT(IO_APFS_CONTAINER), IO_ENTRY_BIT(IO_PLATFORM)},
        },
        .properties_fn = darwin_device_storage_device_properties,
        .conforms_fn = darwin_device_storage_device_conforms,
    },
    [IO_APFS_CONTAINER] = {
        .name = "AppleAPFSContainer", .class = "AppleAPFSContainer", .superclass = "IOService",
        .planes = {
            [IO_SERVICE_PLANE] = {"IOService:/VMIAVirtIOBlock/AppleAPFSContainer", IO_ENTRY_BIT(IO_MEDIA), IO_ENTRY_BIT(IO_STORAGE_DEVICE)},
        },
    },
    [IO_MEDIA] = {
        .name = "Macintosh HD", .class = "AppleAPFSVolume", .superclass = "IOMedia",
        .planes = {
            [IO_SERVICE_PLANE] = {"IOService:/VMIAVirtIOBlock/AppleAPFSContainer/Macintosh HD", 0, IO_ENTRY_BIT(IO_APFS_CONTAINER)},
        },
        .properties_fn = darwin_device_media_properties,
        .conforms_fn = darwin_device_media_conforms,
    },
    [IO_USB_CONTROLLER] = {
        .name = "VMIAUSBHostController", .class = "VMIAUSBHostController", .superclass = "IOUSBHostController",
        .planes = {
            [IO_SERVICE_PLANE] = {"IOService:/VMIAUSBHostController", 0, IO_ENTRY_BIT(IO_PLATFORM)},
        },
        .properties_fn = darwin_device_usb_controller_properties,
        .conforms_fn = darwin_device_usb_controller_conforms,
    },
    [IO_BLUETOOTH] = {
        .name = "VMIABluetoothHCI", .class = "VMIABluetoothHCI", .superclass = "IOBluetoothHCIController",
        .planes = {
            [IO_SERVICE_PLANE] = {"IOService:/VMIABluetoothHCI", 0, IO_ENTRY_BIT(IO_PLATFORM)},
        },
        .properties_fn = darwin_device_bluetooth_properties,
        .conforms_fn = darwin_device_bluetooth_conforms,
    },
    [IO_MEDIA_KEYS] = {
        .name = "VMIAConsumerHID", .class = "VMIAConsumerHID", .superclass = "IOHIDDevice",
        .planes = {
            [IO_SERVICE_PLANE] = {"IOService:/VMIAConsumerHID", 0, IO_ENTRY_BIT(IO_PLATFORM)},
        },
        .properties_fn = darwin_device_consumer_hid_properties,
        .conforms_fn = darwin_device_consumer_hid_conforms,
    },
    [IO_BOOT_POLICY] = {
        .name = "BootPolicy", .class = "BootPolicy", .superclass = "IOService",
        .planes = {
            [IO_SERVICE_PLANE] = {"IOService:/IOResources/BootPolicy", 0, IO_ENTRY_BIT(IO_RESOURCES)},
        },
        .properties_fn = darwin_device_boot_policy_properties,
        .conforms_fn = darwin_device_boot_policy_conforms,
    },
};

static DarwinDevicePropertyTable darwin_iokit_entry_properties(unsigned object) {
    const DarwinRegistryEntry *entry = &darwin_io_registry[object];
    if (entry->properties_fn) return entry->properties_fn();
    return (DarwinDevicePropertyTable){
        .properties = entry->properties,
        .count = entry->property_count,
    };
}

static int darwin_iokit_plane(const char *name) {
    if (!strcmp(name, "IOService")) return IO_SERVICE_PLANE;
    if (!strcmp(name, "IODeviceTree")) return IO_DEVICE_TREE_PLANE;
    if (!strcmp(name, "IOPower")) return IO_POWER_PLANE;
    return -1;
}

static void darwin_iokit_resolve_property(const KernelDarwinDevices *dev, unsigned object, DarwinIOProperty *prop) {
    if (object == IO_PLATFORM && !strcmp(prop->key, "IOPlatformUUID"))
        prop->value = darwin_device_identity(dev)->platform_string;
}

static const DarwinIOProperty *darwin_iokit_find_property(const KernelDarwinDevices *dev, unsigned object,
                                                          const char *key, DarwinIOProperty *storage) {
    const DarwinRegistryEntry *entry = &darwin_io_registry[object];
    if (entry->find_property_fn) return entry->find_property_fn(dev, key, storage);
    DarwinDevicePropertyTable table = darwin_iokit_entry_properties(object);
    for (size_t i = 0; i < table.count; ++i)
        if (!strcmp(table.properties[i].key, key)) {
            *storage = table.properties[i];
            darwin_iokit_resolve_property(dev, object, storage);
            return storage;
        }
    return NULL;
}

enum { IO_WALK_RECURSIVE = 1, IO_WALK_PARENTS = 2 };

// The registry is immutable and fits in a 64-bit mask. Replaying the
// depth-first walk avoids storing pointers or a traversal stack in a port.
// For a registry iterator iokit_matches describes the start, plane and
// flags. iokit_remaining excludes each entry after a successful reply.
static unsigned darwin_iokit_walk(unsigned start, unsigned plane, unsigned flags,
                                  uint64_t remaining, uint64_t *seen) {
    const DarwinRegistryPlaneEntry *location = &darwin_io_registry[start].planes[plane];
    uint64_t links = flags & IO_WALK_PARENTS ? location->parents : location->children;
    for (unsigned i = IO_REGISTRY_ROOT; i < IO_REGISTRY_END; ++i) {
        uint64_t bit = IO_ENTRY_BIT(i);
        if (!(links & bit) || (*seen & bit)) continue;
        *seen |= bit;
        if (remaining & bit) return i;
        if (flags & IO_WALK_RECURSIVE) {
            unsigned child = darwin_iokit_walk(i, plane, flags, remaining, seen);
            if (child) return child;
        }
    }
    return 0;
}

static const DarwinIOProperty *darwin_iokit_search_property(const KernelDarwinDevices *dev, unsigned object,
                                                            const char *key, int plane, uint32_t options,
                                                            DarwinIOProperty *storage) {
    const DarwinRegistryEntry *entry = &darwin_io_registry[object];
    const DarwinIOProperty *property = darwin_iokit_find_property(dev, object, key, storage);
    if (property || !(options & IO_WALK_RECURSIVE) || plane < 0) return property;
    const DarwinRegistryPlaneEntry *location = &entry->planes[plane];
    uint64_t links = options & IO_WALK_PARENTS ? location->parents : location->children;
    for (unsigned index = IO_REGISTRY_ROOT; index < IO_REGISTRY_END; ++index) {
        if (!(links & IO_ENTRY_BIT(index))) continue;
        property = darwin_iokit_search_property(dev, index, key, plane, options, storage);
        if (property) return property;
    }
    return NULL;
}

static int darwin_iokit_conforms(unsigned object, const char *class) {
    if (!strcmp(class, "OSObject")) return 1;
    if (object == IO_ITERATOR) return !strcmp(class, "OSIterator");
    if ((object == IO_POINTER || object == IO_KEYBOARD) && !strcmp(class, "IOHIDEventService")) return 1;
    const DarwinRegistryEntry *entry = &darwin_io_registry[object];
    if (entry->conforms_fn) return entry->conforms_fn(class);
    return !strcmp(class, entry->class) || (entry->superclass && !strcmp(class, entry->superclass)) ||
           !strcmp(class, "IORegistryEntry") ||
           (object != IO_REGISTRY_ROOT && !strcmp(class, "IOService"));
}

static const char *darwin_iokit_superclass(const char *class) {
    if (!class || !*class || !strcmp(class, "OSObject")) return NULL;
    if (!strcmp(class, "IORegistryEntry")) return "OSObject";
    if (!strcmp(class, "IOService")) return "IORegistryEntry";
    if (!strcmp(class, "IOUserClient")) return "IOService";
    for (unsigned entry = IO_REGISTRY_ROOT; entry < IO_REGISTRY_END; ++entry) {
        const DarwinRegistryEntry *e = &darwin_io_registry[entry];
        if (e->class && !strcmp(class, e->class)) {
            if (e->superclass && strcmp(class, e->superclass)) return e->superclass;
            return strcmp(class, "IORegistryEntry") ? "IOService" : "OSObject";
        }
    }
    static const struct { const char *sub, *super; } base_classes[] = {
        {"IOAccelerator", "IOService"},
        {"IOGraphicsAccelerator2", "IOService"},
        {"IOAcceleratorFamily2", "IOGraphicsAccelerator2"},
        {"IOGPU", "IOAccelerator"},
        {"IOGPUFamily", "IOGraphicsAccelerator2"},
        {"IOMobileFramebuffer", "IOService"},
        {"IOHIDDevice", "IOService"},
        {"IOHIDEventService", "IOService"},
        {"IONVRAMController", "IOService"},
        {"IOPMPowerSource", "IOService"},
        {"AppleSMCKeys", "IOService"},
        {"IOEthernetController", "IONetworkController"},
        {"IONetworkController", "IOService"},
        {"IONetworkInterface", "IOService"},
        {"IODisplayParameterHandler", "IOService"},
        {"IOBlockStorageDevice", "IOService"},
        {"IOMedia", "IOStorage"},
        {"IOStorage", "IOService"},
        {"IOUSBHostController", "IOService"},
        {"IOBluetoothHCIController", "IOService"},
        {"IOPlatformDevice", "IOService"},
        {"IOPlatformExpertDevice", "IOPlatformDevice"},
        {"IOResources", "IOService"},
        {"IOHIDLibUserClient", "IOUserClient"},
        {"IOHIDEventServiceUserClient", "IOUserClient"},
        {"IOHIDUserClient", "IOUserClient"},
        {"IOHIDParamUserClient", "IOUserClient"},
        {"IOAccelSharedUserClient", "IOUserClient"},
        {"VMIAAcceleratorUserClient", "IOUserClient"},
        {"IOMobileFramebufferUserClient", "IOUserClient"},
        {"IOSurfaceRootUserClient", "IOUserClient"},
        {"RootDomainUserClient", "IOUserClient"},
        {"AppleSMCClient", "IOUserClient"},
        {"AppleARMBacklightUserClient", "IOUserClient"},
        {"AppleVirtIOSoundUserClient", "IOUserClient"},
        {"IOWatchdogUserClient", "IOUserClient"},
        {"AppleLIFSUserClient", "IOUserClient"},
        {"AppleAPFSUserClient", "IOUserClient"},
        {"AppleKeyStoreUserClient", "IOUserClient"},
        {"AppleCredentialManagerUserClient", "IOUserClient"},
    };
    for (size_t i = 0; i < sizeof(base_classes) / sizeof(base_classes[0]); ++i) {
        if (!strcmp(class, base_classes[i].sub)) return base_classes[i].super;
    }
    return NULL;
}

static int darwin_iokit_reply(const GuestMemory *memory, uint64_t address, uint32_t capacity,
                              DarwinMachHeader header, uint32_t status, const void *data, size_t size);

static int darwin_iokit_port_reply(KernelTask *task, const DarwinHost *darwin, uint64_t address, uint32_t capacity,
                                  DarwinMachHeader header, unsigned object, uint64_t matches) {
    if (capacity < sizeof(DarwinMachPortReply)) return 0x10004004; // MACH_RCV_TOO_LARGE
    DarwinAbiState *state = &task->process->darwin;
    if (object == IO_ACCELERATOR && darwin && darwin->iokit_accelerator_enabled &&
        darwin->iokit_accelerator_enabled() && darwin->iokit_open_accelerator) {
        uint32_t endpoint = 0;
        if (darwin->iokit_open_accelerator(&endpoint))
            return darwin_iokit_reply(task->process->memory, address, capacity, header, DARWIN_IO_RETURN_NO_DEVICE, NULL, 0);
        uint32_t name = darwin_receive_port(state, 0, 0, 0);
        if (!name) {
            if (darwin->service_release) darwin->service_release(endpoint);
            return DARWIN_KERN_NO_SPACE;
        }
        DarwinPort *port = darwin_port(state, name);
        port->kind = DARWIN_PORT_SERVICE;
        port->endpoint = endpoint;
        port->service_flags = DARWIN_SERVICE_FLAG_NONE;
        port->iokit_object = IO_ACCELERATOR;
        int result = darwin_port_reply(task->process->memory, address, header.local_port, port->name, header.id);
        if (!result) ++port->send_refs;
        else {
            if (darwin->service_release) darwin->service_release(endpoint);
            *port = (DarwinPort){0};
        }
        return result;
    }
    DarwinPort *port = NULL;
    if (object != IO_ITERATOR && object != IO_REGISTRY_ITERATOR) {
        for (size_t i = 0; i < state->port_slots; ++i) {
            DarwinPort *candidate = darwin_port_at(state, i);
            if (candidate->kind == DARWIN_PORT_IOKIT && candidate->iokit_object == object) {
                port = candidate;
                break;
            }
        }
    }
    int created = !port;
    if (created) {
        uint32_t name = darwin_receive_port(state, 0, 0, 0);
        if (!name) return DARWIN_KERN_NO_SPACE;
        port = darwin_port(state, name);
        port->kind = DARWIN_PORT_IOKIT;
        port->iokit_object = (uint16_t)object;
        port->iokit_matches = matches;
        port->iokit_remaining = object == IO_REGISTRY_ITERATOR ? UINT64_MAX : matches;
    }
    if (port->send_refs == UINT16_MAX) return DARWIN_KERN_NO_SPACE;
    int result = darwin_port_reply(task->process->memory, address, header.local_port, port->name, header.id);
    if (!result) ++port->send_refs;
    else if (created) *port = (DarwinPort){0};
    return result;
}

static uint32_t darwin_iokit_import_port(DarwinAbiState *state, const DarwinHost *darwin, uint16_t object) {
    if (object == IO_ACCELERATOR && darwin && darwin->iokit_accelerator_enabled &&
        darwin->iokit_accelerator_enabled() && darwin->iokit_open_accelerator) {
        uint32_t endpoint = 0;
        if (darwin->iokit_open_accelerator(&endpoint)) return 0;
        uint32_t name = darwin_receive_port(state, 0, 0, 0);
        if (!name) {
            if (darwin->service_release) darwin->service_release(endpoint);
            return 0;
        }
        DarwinPort *port = darwin_port(state, name);
        port->kind = DARWIN_PORT_SERVICE;
        port->endpoint = endpoint;
        port->service_flags = DARWIN_SERVICE_FLAG_NONE;
        port->iokit_object = IO_ACCELERATOR;
        port->send_refs = 1;
        return name;
    }
    DarwinPort *port = NULL;
    if (object != IO_ITERATOR && object != IO_REGISTRY_ITERATOR) {
        for (size_t i = 0; i < state->port_slots; ++i) {
            DarwinPort *candidate = darwin_port_at(state, i);
            if (candidate->kind == DARWIN_PORT_IOKIT && candidate->iokit_object == object) {
                port = candidate;
                break;
            }
        }
    }
    if (!port) {
        uint32_t name = darwin_receive_port(state, 0, 0, 0);
        if (!name) return 0;
        port = darwin_port(state, name);
        port->kind = DARWIN_PORT_IOKIT;
        port->iokit_object = object;
    }
    if (port->send_refs == UINT16_MAX) return 0;
    ++port->send_refs;
    return port->name;
}

static int darwin_iokit_reply(const GuestMemory *memory, uint64_t address, uint32_t capacity,
                             DarwinMachHeader header, uint32_t status, const void *data, size_t size) {
    struct {
        DarwinMachHeader header;
        uint8_t ndr[8];
        uint32_t status;
        uint8_t data[DARWIN_IO_INBAND_MAX + 32];
    } reply = {.header = header, .ndr = {[4] = 1}, .status = status};
    const uint32_t trailer[] = {0, 8};
    if (size > sizeof(reply.data) - sizeof(trailer)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (size) memcpy(reply.data, data, size);
    memcpy(reply.data + size, trailer, sizeof(trailer));
    reply.header.size = sizeof(DarwinMachHeader) + sizeof(reply.ndr) + sizeof(reply.status) + (uint32_t)size;
    size_t total = reply.header.size + sizeof(trailer);
    if (total > capacity) return 0x10004004;
    return guest_copy_out(memory, address, &reply, total) ? DARWIN_KERN_INVALID_ADDRESS : 0;
}

static int darwin_iokit_string_reply(const GuestMemory *memory, uint64_t address, uint32_t capacity,
                                    DarwinMachHeader header, const char *value) {
    struct { uint32_t offset, count; char value[DARWIN_IO_PATH_MAX]; } body = {0};
    body.count = (uint32_t)strlen(value) + 1;
    memcpy(body.value, value, body.count);
    size_t size = 8 + ((body.count + 3) & ~3u);
    return darwin_iokit_reply(memory, address, capacity, header, 0, &body, size);
}

static const uint8_t darwin_iokit_ndr[8] = {[4] = 1};

static int darwin_iokit_open(KernelTask *task, const DarwinHost *darwin, uint64_t address, uint32_t sent,
                             uint32_t capacity, DarwinMachHeader header, unsigned object, const uint8_t *bytes) {
    typedef struct {
        DarwinMachHeader header;
        uint32_t descriptors;
        DarwinMachPortDescriptor owner;
        DarwinMachOolDescriptor properties;
        uint8_t ndr[8];
        uint32_t type;
        uint8_t property_ndr[8];
        uint32_t property_size;
    } OpenRequest;
    _Static_assert(sizeof(OpenRequest) == 80, "IOServiceOpen request");
    typedef struct {
        DarwinMachHeader header;
        uint32_t descriptors;
        DarwinMachPortDescriptor connection;
        uint8_t ndr[8];
        uint32_t status, trailer_type, trailer_size;
    } OpenReply;
    _Static_assert(sizeof(OpenReply) == 60, "IOServiceOpen reply and trailer");

    if (sent != sizeof(OpenRequest)) return DARWIN_KERN_INVALID_ARGUMENT;
    OpenRequest request;
    memcpy(&request, bytes, sizeof(request));
    const GuestMemory *memory = task->process->memory;
    uint32_t status = 0;
    if (!(request.header.bits & 0x80000000u) || request.descriptors != 2 ||
        request.owner.name != DARWIN_TASK_SELF || request.owner.type || request.owner.disposition != MACH_COPY_SEND ||
        request.properties.type != 1 || request.properties.address || request.properties.size || request.property_size ||
        memcmp(request.ndr, darwin_iokit_ndr, sizeof(request.ndr)) ||
        memcmp(request.property_ndr, darwin_iokit_ndr, sizeof(request.property_ndr))) {
        status = DARWIN_IO_RETURN_BAD_ARGUMENT;
    } else if ((object == IO_POINTER || object == IO_KEYBOARD || object == IO_MEDIA_KEYS) ?
               (request.type != DARWIN_HID_CONNECT_MANAGER &&
                request.type != DARWIN_HID_CONNECT_EVENT_SERVICE && request.type != 0) :
               (object == IO_HID_SYSTEM || object == IO_WATCHDOG) ? request.type > 1 :
               ((object != IO_SURFACE_ROOT && object != IO_FRAMEBUFFER && object != IO_PM_ROOT_DOMAIN &&
                 object != IO_ACCELERATOR && object != IO_SMC &&
                 object != IO_BACKLIGHT && object != IO_VIRTIO_SOUND && object != IO_LIFS &&
                 object != IO_APFS_CONTAINER && object != IO_APPLE_KEYSTORE &&
                 object != IO_APPLE_CREDENTIAL_MANAGER && object != IO_BOOT_POLICY &&
                 object != IO_ENDPOINT_SECURITY) || request.type)) {
        status = DARWIN_IO_RETURN_UNSUPPORTED;
    } else if ((object == IO_POINTER || object == IO_KEYBOARD || object == IO_MEDIA_KEYS) &&
               kernel_cred_guest_id(task, KERNEL_UID_MAP, kernel_task_cred(task)->euid) != 0 &&
               kernel_cred_guest_id(task, KERNEL_UID_MAP, kernel_task_cred(task)->euid) != 88 &&
               kernel_cred_guest_id(task, KERNEL_UID_MAP, kernel_task_cred(task)->euid) != 261) {
        status = DARWIN_IO_RETURN_NOT_PERMITTED;
    } else {
        static const char *const client_classes[] = {
            "IOSurfaceRootUserClient", "IOUserClient", "IOService", "IORegistryEntry", "OSObject", NULL,
        };
        static const char *const service_classes[] = {"IOSurfaceRoot", NULL};
        static const char *const framebuffer_classes[] = {
            "IOMobileFramebufferUserClient", "IOUserClient", "IOService", "IORegistryEntry", "OSObject", NULL,
        };
        static const char *const framebuffer_services[] = {"VMIAFramebuffer", "IOMobileFramebuffer", NULL};
        static const char *const hid_classes[] = {
            "IOHIDLibUserClient", "IOHIDEventServiceUserClient", "IOUserClient", "IOService", "IORegistryEntry", "OSObject", NULL,
        };
        static const char *const hid_services[] = {"VMIAAbsolutePointer", "IOHIDDevice", "IOHIDEventService", NULL};
        static const char *const hid_kbd_services[] = {"VMIAKeyboard", "IOHIDDevice", "IOHIDEventService", NULL};
        static const char *const hid_consumer_services[] = {"VMIAConsumerHID", "IOHIDDevice", "IOHIDEventService", NULL};
        static const char *const hid_system_classes[] = {
            "IOHIDUserClient", "IOHIDParamUserClient", "IOUserClient", "IOService", "IORegistryEntry", "OSObject", NULL,
        };
        static const char *const hid_system_services[] = {"IOHIDSystem", NULL};
        static const char *const pm_classes[] = {
            "RootDomainUserClient", "IOUserClient", "IOService", "IORegistryEntry", "OSObject", NULL,
        };
        static const char *const pm_services[] = {"IOPMrootDomain", "IOService", NULL};
        static const char *const accel_classes[] = {
            "IOAccelSharedUserClient", "VMIAAcceleratorUserClient", "IOUserClient", "IOService", "IORegistryEntry", "OSObject", NULL,
        };
        static const char *const accel_services[] = {"IOAccelerator", "VMIAAccelerator", "IOService", NULL};
        static const char *const smc_classes[] = {
            "AppleSMCClient", "IOUserClient", "IOService", "IORegistryEntry", "OSObject", NULL,
        };
        static const char *const smc_services[] = {"AppleSMC", "AppleSMCKeys", "IOService", NULL};
        static const char *const bl_classes[] = {
            "AppleARMBacklightUserClient", "IOUserClient", "IOService", "IORegistryEntry", "OSObject", NULL,
        };
        static const char *const bl_services[] = {"AppleARMBacklight", "IODisplayParameterHandler", "IOService", NULL};
        static const char *const vsnd_classes[] = {
            "AppleVirtIOSoundUserClient", "IOUserClient", "IOService", "IORegistryEntry", "OSObject", NULL,
        };
        static const char *const vsnd_services[] = {"AppleVirtIOSound", "IOService", NULL};
        static const char *const wdt_classes[] = {
            "IOWatchdogUserClient", "IOUserClient", "IOService", "IORegistryEntry", "OSObject", NULL,
        };
        static const char *const wdt_services[] = {"IOWatchdog", "AppleARMWatchdogTimer", "IOService", NULL};
        static const char *const lifs_classes[] = {
            "AppleLIFSUserClient", "IOUserClient", "IOService", "IORegistryEntry", "OSObject", NULL,
        };
        static const char *const lifs_services[] = {"com_apple_filesystems_lifs", "IOService", NULL};
        static const char *const apfs_classes[] = {
            "AppleAPFSUserClient", "IOUserClient", "IOService", "IORegistryEntry", "OSObject", NULL,
        };
        static const char *const apfs_services[] = {"AppleAPFSContainer", "IOService", NULL};
        static const char *const aks_classes[] = {
            "AppleKeyStoreUserClient", "IOUserClient", "IOService", "IORegistryEntry", "OSObject", NULL,
        };
        static const char *const aks_services[] = {"AppleKeyStore", "IOService", NULL};
        static const char *const acm_classes[] = {
            "AppleCredentialManagerUserClient", "IOUserClient", "IOService", "IORegistryEntry", "OSObject", NULL,
        };
        static const char *const acm_services[] = {"AppleCredentialManager", "IOService", NULL};
        static const char *const bp_classes[] = {
            "BootPolicyUserClient", "IOUserClient", "IOService", "IORegistryEntry", "OSObject", NULL,
        };
        static const char *const bp_services[] = {"BootPolicy", "IOService", NULL};
        static const char *const es_classes[] = {
            "EndpointSecurityDriverClient", "IOUserClient", "IOService", "IORegistryEntry", "OSObject", NULL,
        };
        static const char *const es_services[] = {"EndpointSecurityDriver", "IOService", NULL};
        DarwinSandboxIOClient client = {client_classes, service_classes};
        if (object == IO_APFS_CONTAINER) client = (DarwinSandboxIOClient){apfs_classes, apfs_services};
        if (object == IO_LIFS) client = (DarwinSandboxIOClient){lifs_classes, lifs_services};
        if (object == IO_FRAMEBUFFER) client = (DarwinSandboxIOClient){framebuffer_classes, framebuffer_services};
        if (object == IO_POINTER) client = (DarwinSandboxIOClient){hid_classes, hid_services};
        if (object == IO_KEYBOARD) client = (DarwinSandboxIOClient){hid_classes, hid_kbd_services};
        if (object == IO_MEDIA_KEYS) client = (DarwinSandboxIOClient){hid_classes, hid_consumer_services};
        if (object == IO_HID_SYSTEM) client = (DarwinSandboxIOClient){hid_system_classes, hid_system_services};
        if (object == IO_PM_ROOT_DOMAIN) client = (DarwinSandboxIOClient){pm_classes, pm_services};
        if (object == IO_ACCELERATOR) client = (DarwinSandboxIOClient){accel_classes, accel_services};
        if (object == IO_SMC) client = (DarwinSandboxIOClient){smc_classes, smc_services};
        if (object == IO_BACKLIGHT) client = (DarwinSandboxIOClient){bl_classes, bl_services};
        if (object == IO_VIRTIO_SOUND) client = (DarwinSandboxIOClient){vsnd_classes, vsnd_services};
        if (object == IO_WATCHDOG) client = (DarwinSandboxIOClient){wdt_classes, wdt_services};
        if (object == IO_APPLE_KEYSTORE) client = (DarwinSandboxIOClient){aks_classes, aks_services};
        if (object == IO_APPLE_CREDENTIAL_MANAGER) client = (DarwinSandboxIOClient){acm_classes, acm_services};
        if (object == IO_BOOT_POLICY) client = (DarwinSandboxIOClient){bp_classes, bp_services};
        if (object == IO_ENDPOINT_SECURITY) client = (DarwinSandboxIOClient){es_classes, es_services};
        if (kernel_ptable_darwin_sandbox_iokit_open(kernel_cred_table(task->process), task->process->pid, &client))
            status = DARWIN_IO_RETURN_NOT_PERMITTED;
    }
    if (status) return darwin_iokit_reply(memory, address, capacity, header, status, NULL, 0);
    if (capacity < sizeof(OpenReply)) return 0x10004004; // MACH_RCV_TOO_LARGE
    DarwinAbiState *state = &task->process->darwin;
    if (object == IO_ACCELERATOR && !state->gpu_ready) {
        kernel_gpu_context_init(&state->gpu, darwin ? darwin->gpu_backend : NULL);
        if (state->gpu.backend && state->gpu.backend->context_create && !state->gpu.backend_ctx) {
            kernel_gpu_context_destroy(&state->gpu);
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_NO_DEVICE, NULL, 0);
        }
        state->gpu_ready = 1;
    }
    uint32_t name = darwin_receive_port(state, 0, 0, 0);
    if (!name) return DARWIN_KERN_NO_SPACE;
    DarwinPort *port = darwin_port(state, name);
    port->kind = DARWIN_PORT_IOKIT;
    port->iokit_object = IO_SURFACE_CLIENT;
    if (object == IO_FRAMEBUFFER) port->iokit_object = IO_FRAMEBUFFER_CLIENT;
    if (object == IO_POINTER)
        port->iokit_object = request.type == DARWIN_HID_CONNECT_MANAGER ? IO_HID_CLIENT : IO_HID_EVENT_POINTER_CLIENT;
    if (object == IO_KEYBOARD)
        port->iokit_object = request.type == DARWIN_HID_CONNECT_MANAGER ? IO_HID_KBD_CLIENT : IO_HID_EVENT_KBD_CLIENT;
    if (object == IO_MEDIA_KEYS)
        port->iokit_object = IO_HID_EVENT_CONSUMER_CLIENT;
    if (object == IO_HID_SYSTEM) port->iokit_object = IO_HID_SYSTEM_CLIENT;
    if (object == IO_PM_ROOT_DOMAIN) port->iokit_object = IO_PM_ROOT_DOMAIN_CLIENT;
    if (object == IO_SMC) port->iokit_object = IO_SMC_CLIENT;
    if (object == IO_BACKLIGHT) port->iokit_object = IO_BACKLIGHT_CLIENT;
    if (object == IO_VIRTIO_SOUND) port->iokit_object = IO_VIRTIO_SOUND_CLIENT;
    if (object == IO_LIFS) port->iokit_object = IO_LIFS_CLIENT;
    if (object == IO_APFS_CONTAINER) port->iokit_object = IO_APFS_CLIENT;
    if (object == IO_APPLE_KEYSTORE) port->iokit_object = IO_APPLE_KEYSTORE_CLIENT;
    if (object == IO_APPLE_CREDENTIAL_MANAGER) port->iokit_object = IO_APPLE_CREDENTIAL_MANAGER_CLIENT;
    if (object == IO_WATCHDOG) port->iokit_object = IO_WATCHDOG_CLIENT;
    if (object == IO_BOOT_POLICY) port->iokit_object = IO_BOOT_POLICY_CLIENT;
    if (object == IO_ENDPOINT_SECURITY) port->iokit_object = IO_ENDPOINT_SECURITY_CLIENT;
    if (object == IO_ACCELERATOR) port->iokit_object = IO_ACCELERATOR_CLIENT;
    port->send_refs = 1;
    header.bits |= 0x80000000u;
    header.size = offsetof(OpenReply, trailer_type);
    OpenReply reply = {.header = header, .descriptors = 1, .connection = {.name = name, .disposition = MACH_MOVE_SEND},
                        .ndr = {[4] = 1}, .trailer_size = 8};
    if (!guest_copy_out(memory, address, &reply, sizeof(reply))) return DARWIN_KERN_SUCCESS;
    *port = (DarwinPort){0};
    return DARWIN_KERN_INVALID_ADDRESS;
}

static int darwin_surface_info_rpc(KernelTask *task, const DarwinHost *darwin,
                                  uint32_t connection, uint64_t address, uint32_t capacity, DarwinMachHeader header,
                                  const DarwinIOMethod *request) {
    const GuestMemory *memory = task->process->memory;
    int lookup = request->selector == DARWIN_SURFACE_LOOKUP_PORT;
    if (request->scalar_count != 1 || request->output_scalars || request->output_size < DARWIN_SURFACE_INFO_SIZE)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    uint64_t scalar;
    memcpy(&scalar, request->scalars, sizeof(scalar));
    struct {
        uint32_t size;
        DarwinSurfaceInfo info;
        uint32_t scalar_count, ool_size[2];
    } body = {.size = sizeof(body.info)};
    uint32_t status;
    if (lookup) {
        const DarwinPort *port = scalar <= UINT32_MAX ? darwin_port(&task->process->darwin, (uint32_t)scalar) : NULL;
        if (request->input_size) status = DARWIN_IO_RETURN_BAD_ARGUMENT;
        else if (!port || port->kind != DARWIN_PORT_SURFACE || !port->send_refs) status = DARWIN_IO_RETURN_NOT_FOUND;
        else status = kernel_darwin_surface_lookup(task, darwin, connection, port->object, &body.info);
    } else {
        DarwinSurfaceLayout layout;
        status = scalar ? DARWIN_IO_RETURN_UNSUPPORTED :
                 darwin_iokit_surface_layout(request->input, request->input_size, memory->page_size, &layout);
        if (!status) status = kernel_darwin_surface_create(task, darwin, connection, &layout, &body.info);
    }
    if (status) return darwin_iokit_reply(memory, address, capacity, header, status, NULL, 0);
    int result = darwin_iokit_reply(memory, address, capacity, header, 0, &body, sizeof(body));
    if (result) kernel_darwin_surface_cancel_view(task, connection, body.info.id);
    return result;
}

static int darwin_surface_export_rpc(KernelTask *task, const DarwinHost *darwin, uint32_t connection,
                                     uint64_t address, uint32_t capacity, DarwinMachHeader header,
                                     const DarwinIOMethod *request) {
    const GuestMemory *memory = task->process->memory;
    if (request->scalar_count != 2 || request->input_size || request->output_size || request->output_scalars != 1)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    uint64_t scalars[2];
    memcpy(scalars, request->scalars, sizeof(scalars));
    if (scalars[0] > UINT32_MAX || scalars[1])
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    DarwinAbiState *state = &task->process->darwin;
    KernelObjectId object = kernel_darwin_surface_find(state, connection, (uint32_t)scalars[0]);
    if (!kernel_object_valid(object))
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_NOT_FOUND, NULL, 0);
    uint32_t name = darwin_import_object_port(state, task->process->instance, object);
    if (!name) return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_NO_MEMORY, NULL, 0);
    const struct {
        uint32_t size, scalar_count;
        uint64_t port, ool_size;
    } body = {.scalar_count = 1, .port = name};
    int result = darwin_iokit_reply(memory, address, capacity, header, 0, &body, sizeof(body));
    if (result) {
        const uint64_t drop[6] = {DARWIN_TASK_SELF, name, 0, UINT32_MAX};
        darwin_port_mod_refs(state, darwin, drop);
    }
    return result;
}

static void darwin_iokit_send_async_complete(KernelTask *task, const DarwinHost *darwin,
                                             uint32_t wake_port_name, const uint64_t refs[8],
                                             uint32_t async_result,
                                             const uint64_t *async_args, uint32_t async_arg_count) {
    DarwinPort *wake_target = darwin_port(&task->process->darwin, wake_port_name);
    if (!wake_target || wake_target->kind != DARWIN_PORT_RECEIVE) return;
    if (async_arg_count > 16) async_arg_count = 16;
    uint32_t content_sz = 4u + async_arg_count * (uint32_t)sizeof(uint64_t);
    uint32_t body_bytes = 72u + content_sz;
    uint32_t aligned_body = (body_bytes + 3u) & ~3u;
    DarwinMachPacket *pkt = calloc(1, sizeof(*pkt) + aligned_body);
    if (!pkt) return;
    pkt->header = (DarwinMachHeader){
        .bits = MACH_MOVE_SEND << 8,
        .size = (uint32_t)sizeof(DarwinMachHeader) + aligned_body,
        .local_port = wake_target->name,
        .id = 53, // kOSNotificationMessageID (OSNotificationHeader64)
    };
    uint32_t msg_type = 150; // kIOAsyncCompletionNotificationType
    memcpy(pkt->body + 0, &content_sz, 4);
    memcpy(pkt->body + 4, &msg_type, 4);
    memcpy(pkt->body + 8, refs, 8 * sizeof(uint64_t));
    memcpy(pkt->body + 72, &async_result, 4);
    if (async_arg_count && async_args)
        memcpy(pkt->body + 76, async_args, (size_t)async_arg_count * sizeof(uint64_t));
    darwin_mach_enqueue(task, darwin, wake_target, pkt);
}

static DarwinSharedEvent *darwin_shared_event_find(DarwinAbiState *state, uint32_t event_port) {
    if (!event_port) return NULL;
    for (size_t i = 0; i < DARWIN_SHARED_EVENTS_MAX; ++i)
        if (state->shared_events[i].active && state->shared_events[i].port_name == event_port)
            return &state->shared_events[i];
    return NULL;
}

static DarwinSharedEventListener *darwin_shared_event_listener_find(DarwinAbiState *state, uint64_t listener_obj) {
    if (!listener_obj) return NULL;
    for (size_t i = 0; i < DARWIN_SHARED_EVENT_LISTENERS_MAX; ++i)
        if (state->shared_event_listeners[i].active &&
            state->shared_event_listeners[i].listener_obj == listener_obj)
            return &state->shared_event_listeners[i];
    return NULL;
}

static uint32_t darwin_shared_event_signal(KernelTask *task, const DarwinHost *darwin,
                                           uint32_t event_port, uint64_t new_value) {
    DarwinAbiState *state = &task->process->darwin;
    const GuestMemory *memory = task->process->memory;
    DarwinSharedEvent *ev = darwin_shared_event_find(state, event_port);
    if (ev && ev->value_va) {
        if (guest_copy_out(memory, ev->value_va, &new_value, sizeof(new_value)))
            return DARWIN_IO_RETURN_VM_ERROR;
    }
    for (size_t i = 0; i < DARWIN_SHARED_EVENT_WAITERS_MAX; ++i) {
        DarwinSharedEventWaiter *w = &state->shared_event_waiters[i];
        if (!w->active || w->event_port != event_port || new_value < w->target_value) continue;
        DarwinSharedEventListener *l = darwin_shared_event_listener_find(state, w->listener_obj);
        if (l) {
            uint64_t args[3] = {w->block_copy, w->event_obj, new_value};
            darwin_iokit_send_async_complete(task, darwin, l->wake_port, l->refs, 0, args, 3);
        }
        w->active = 0;
    }
    return 0;
}

static uint32_t darwin_shared_event_wait(KernelTask *task, uint32_t event_port,
                                         uint64_t target_value, uint64_t timeout_ms) {
    (void)timeout_ms;
    DarwinAbiState *state = &task->process->darwin;
    const GuestMemory *memory = task->process->memory;
    DarwinSharedEvent *ev = darwin_shared_event_find(state, event_port);
    if (!ev || !ev->value_va) return 0;
    uint64_t cur = 0;
    if (guest_copy_in(memory, ev->value_va, &cur, sizeof(cur))) return DARWIN_IO_RETURN_VM_ERROR;
    return cur >= target_value ? 0 : 0xe00002d6u; // kIOReturnTimeout
}

static int darwin_surface_client_rpc(KernelTask *task, const DarwinHost *darwin,
                                     DarwinPort *port, uint64_t address,
                                     uint32_t capacity, DarwinMachHeader header, uint32_t id,
                                     const uint8_t *args, size_t size) {
    const GuestMemory *memory = task->process->memory;
    if (id == DARWIN_IO_SERVICE_CLOSE && !size && port->iokit_object == IO_SURFACE_CLIENT) {
        if (capacity < sizeof(DarwinMachStatusReply)) return 0x10004004; // MACH_RCV_TOO_LARGE
        if (guest_memory_prefix(memory, (GuestAddress){address}, sizeof(DarwinMachStatusReply), GUEST_WRITE) !=
            sizeof(DarwinMachStatusReply)) return DARWIN_KERN_INVALID_ADDRESS;
        uint32_t status = kernel_darwin_surface_drop(task, port->name, 0);
        if (status) return darwin_iokit_reply(memory, address, capacity, header, status, NULL, 0);
        int result = darwin_iokit_reply(memory, address, capacity, header, 0, NULL, 0);
        if (!result) port->iokit_object = IO_CLOSED_CLIENT;
        return result;
    }
    if (port->iokit_object != IO_SURFACE_CLIENT || id != DARWIN_IO_CONNECT_METHOD)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_UNSUPPORTED, NULL, 0);
    DarwinIOMethod request;
    if (!darwin_iokit_method(args, size, &request))
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    if (request.selector == DARWIN_SURFACE_CREATE || request.selector == DARWIN_SURFACE_LOOKUP_PORT)
        return darwin_surface_info_rpc(task, darwin, port->name, address, capacity, header, &request);
    if (request.selector == DARWIN_SURFACE_EXPORT_PORT)
        return darwin_surface_export_rpc(task, darwin, port->name, address, capacity, header, &request);
    if (request.selector == 36) { // IOSurfaceSharedEventCreate
        if (request.output_scalars < 2 || request.output_scalars > 16)
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
        DarwinAbiState *state = &task->process->darwin;
        size_t slot = DARWIN_SHARED_EVENTS_MAX;
        for (size_t i = 0; i < DARWIN_SHARED_EVENTS_MAX; ++i) {
            if (!state->shared_events[i].active) { slot = i; break; }
        }
        if (slot == DARWIN_SHARED_EVENTS_MAX)
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_NO_MEMORY, NULL, 0);
        if (!state->shared_event_page) {
            int64_t page_va = darwin_map_shareable(task, darwin, memory->page_size);
            if (page_va < 0)
                return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_NO_MEMORY, NULL, 0);
            state->shared_event_page = (uint64_t)page_va;
        }
        uint32_t ev_port = darwin_receive_port(state, 0x10u, 1, 0); // MPO_INSERT_SEND_RIGHT
        if (!ev_port)
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_NO_MEMORY, NULL, 0);
        uint64_t options = 0;
        if (request.scalar_count >= 1 && request.scalars) memcpy(&options, request.scalars, sizeof(options));
        uint64_t value_va = state->shared_event_page + slot * 64u;
        uint64_t zero = 0;
        (void)guest_copy_out(memory, value_va, &zero, sizeof(zero));
        state->shared_events[slot] = (DarwinSharedEvent){
            .active = 1,
            .port_name = ev_port,
            .options = (uint32_t)options,
            .trace_id = ++state->shared_event_next_trace_id,
            .value_va = value_va,
        };
        uint64_t out_scalars[16] = {0};
        out_scalars[0] = ev_port;
        out_scalars[1] = value_va;
        uint8_t out_body[256] = {0};
        uint32_t out_sz = 0, out_sc = request.output_scalars;
        memcpy(out_body, &out_sz, 4);
        memcpy(out_body + 4, &out_sc, 4);
        memcpy(out_body + 8, out_scalars, (size_t)out_sc * sizeof(uint64_t));
        return darwin_iokit_reply(memory, address, capacity, header, 0, out_body,
                                  8 + (size_t)out_sc * sizeof(uint64_t) + 8);
    }
    if (request.selector == 38) { // IOSurfaceSharedEventGetInfo
        if (request.scalar_count < 1 || !request.scalars || request.output_scalars > 16)
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
        uint64_t ev_port = 0;
        memcpy(&ev_port, request.scalars, sizeof(ev_port));
        DarwinSharedEvent *ev = darwin_shared_event_find(&task->process->darwin, (uint32_t)ev_port);
        uint64_t out_scalars[16] = {0};
        if (ev) {
            out_scalars[2] = ev->trace_id;
            out_scalars[3] = (ev->options & 1u) ? 1u : 0u;
        }
        uint8_t out_body[256] = {0};
        uint32_t out_sz = 0, out_sc = request.output_scalars;
        memcpy(out_body, &out_sz, 4);
        memcpy(out_body + 4, &out_sc, 4);
        if (out_sc) memcpy(out_body + 8, out_scalars, (size_t)out_sc * sizeof(uint64_t));
        return darwin_iokit_reply(memory, address, capacity, header, 0, out_body,
                                  8 + (size_t)out_sc * sizeof(uint64_t) + 8);
    }
    if (request.selector == 39) { // IOSurfaceSharedEventNotifyEventListener
        if (request.scalar_count < 5 || !request.scalars)
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
        uint64_t in[5];
        memcpy(in, request.scalars, sizeof(in));
        uint32_t ev_port = (uint32_t)in[0];
        uint64_t listener_obj = in[1], event_obj = in[2], block_copy = in[3], target_value = in[4];
        DarwinAbiState *state = &task->process->darwin;
        DarwinSharedEventListener *l = darwin_shared_event_listener_find(state, listener_obj);
        if (!l) return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_NOT_FOUND, NULL, 0);
        DarwinSharedEvent *ev = darwin_shared_event_find(state, ev_port);
        uint64_t cur_val = target_value;
        int already_signaled = 1;
        if (ev && ev->value_va && !guest_copy_in(memory, ev->value_va, &cur_val, sizeof(cur_val)))
            already_signaled = (cur_val >= target_value);
        if (already_signaled) {
            uint64_t cb_args[3] = {block_copy, event_obj, cur_val};
            darwin_iokit_send_async_complete(task, darwin, l->wake_port, l->refs, 0, cb_args, 3);
        } else {
            size_t slot = DARWIN_SHARED_EVENT_WAITERS_MAX;
            for (size_t i = 0; i < DARWIN_SHARED_EVENT_WAITERS_MAX; ++i) {
                if (!state->shared_event_waiters[i].active) { slot = i; break; }
            }
            if (slot == DARWIN_SHARED_EVENT_WAITERS_MAX)
                return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_NO_MEMORY, NULL, 0);
            state->shared_event_waiters[slot] = (DarwinSharedEventWaiter){
                .active = 1,
                .event_port = ev_port,
                .listener_obj = listener_obj,
                .event_obj = event_obj,
                .block_copy = block_copy,
                .target_value = target_value,
            };
        }
        uint8_t out_body[16] = {0};
        return darwin_iokit_reply(memory, address, capacity, header, 0, out_body, sizeof(out_body));
    }
    if (request.selector == 41) { // IOSurfaceSharedEventRemoveEventListener
        if (request.scalar_count < 1 || !request.scalars)
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
        uint64_t listener_obj = 0;
        memcpy(&listener_obj, request.scalars, sizeof(listener_obj));
        DarwinAbiState *state = &task->process->darwin;
        for (size_t i = 0; i < DARWIN_SHARED_EVENT_LISTENERS_MAX; ++i)
            if (state->shared_event_listeners[i].active &&
                state->shared_event_listeners[i].listener_obj == listener_obj)
                state->shared_event_listeners[i].active = 0;
        for (size_t i = 0; i < DARWIN_SHARED_EVENT_WAITERS_MAX; ++i)
            if (state->shared_event_waiters[i].active &&
                state->shared_event_waiters[i].listener_obj == listener_obj)
                state->shared_event_waiters[i].active = 0;
        uint8_t out_body[16] = {0};
        return darwin_iokit_reply(memory, address, capacity, header, 0, out_body, sizeof(out_body));
    }
    if (request.selector == 57) { // kIOSurfaceMethodSetCoreVideoBridgedKeys
        if (request.output_scalars > 16 || request.output_size > 1024)
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
        uint8_t out_body[1280] = {0};
        uint32_t out_sz = request.output_size, out_sc = request.output_scalars;
        memcpy(out_body, &out_sz, 4);
        size_t off = 4 + ((out_sz + 3u) & ~3u);
        memcpy(out_body + off, &out_sc, 4);
        off += 4 + (size_t)out_sc * sizeof(uint64_t) + 8;
        return darwin_iokit_reply(memory, address, capacity, header, 0, out_body, off);
    }
    if (request.selector != DARWIN_SURFACE_LIMITS)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_UNSUPPORTED, NULL, 0);
    enum { LIMIT_WORDS = 10 };
    if (request.scalar_count || request.input_size || request.output_scalars ||
        request.output_size < LIMIT_WORDS * sizeof(uint32_t))
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);

    // IOSurface encodes limits and alignment masks in its v1.0 connection information.
    // The base and plane offset align to a page of this guest's virtual memory.
    uint32_t page = (uint32_t)memory->page_size;
    const struct {
        uint32_t size, limits[LIMIT_WORDS], scalar_count, ool_size[2];
    } body = {.size = sizeof(body.limits), .limits = {DARWIN_SURFACE_MAX_DIMENSION - 1, DARWIN_SURFACE_ROW_ALIGNMENT - 1,
        DARWIN_SURFACE_MAX_ROW, 0, page, 0, page, 0, 65536, 0}};
    return darwin_iokit_reply(memory, address, capacity, header, 0, &body, sizeof(body));
}

static int darwin_framebuffer_client_rpc(KernelTask *task, const DarwinHost *darwin, DarwinPort *port, uint64_t address,
                                        uint32_t capacity, DarwinMachHeader header, uint32_t id,
                                        const uint8_t *args, size_t size) {
    const GuestMemory *memory = task->process->memory;
    if (id == DARWIN_IO_SERVICE_CLOSE && !size) {
        int result = darwin_iokit_reply(memory, address, capacity, header, 0, NULL, 0);
        if (!result) port->iokit_object = IO_CLOSED_CLIENT;
        return result;
    }
    if (id != DARWIN_IO_CONNECT_METHOD)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_UNSUPPORTED, NULL, 0);
    DarwinIOMethod request;
    if (!darwin_iokit_method(args, size, &request))
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    if (request.selector == 12 || request.selector == 15 || request.selector == 22 || request.selector == 25 ||
        request.selector == 28 || request.selector == 29 || request.selector == 33 || request.selector == 50 ||
        request.selector == 55 || request.selector == 57 || request.selector == 72 || request.selector == 74 ||
        request.selector == 79 || request.selector == 88) {
        if (request.output_scalars > 16 || request.output_size > 1024)
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
        uint8_t out_body[1280] = {0};
        size_t off = 0;
        uint32_t out_sz = request.output_size;
        memcpy(out_body + off, &out_sz, 4);
        if (request.selector == 29 && out_sz >= 8) {
            /* IOMobileFramebufferGetDisplayArea returns panel_physical_size as float[2]
             * in portrait/panel-native {height_in, width_in} order; SkyLight's
             * internal_panel path swaps panelPhysicalSize x/y back to landscape. */
            float area[2] = {(float)DARWIN_FRAMEBUFFER_HEIGHT / 96.0f, (float)DARWIN_FRAMEBUFFER_WIDTH / 96.0f};
            memcpy(out_body + 4, area, sizeof(area));
        }
        off += 4 + ((out_sz + 3u) & ~3u);
        uint32_t out_sc = request.output_scalars;
        memcpy(out_body + off, &out_sc, 4);
        off += 4;
        uint64_t vals[16] = {0};
        if (request.selector == 25 && out_sc >= 1) vals[0] = 1; // GetDigitalOutState: connected
        if (request.selector == 28 && out_sc >= 1) vals[0] = 0x00480000u; // GetDotPitch: 72.0 (16.16)
        if (request.selector == 29 && out_sc >= 2) { vals[0] = 340; vals[1] = 190; } // GetDisplayArea (mm)
        if (out_sc) memcpy(out_body + off, vals, out_sc * sizeof(uint64_t));
        off += (size_t)out_sc * sizeof(uint64_t) + 8;
        return darwin_iokit_reply(memory, address, capacity, header, 0, out_body, off);
    }
    uint32_t inputs, outputs;
    switch (request.selector) {
    case DARWIN_FRAMEBUFFER_GET_DISPLAY_SIZE: inputs = 0; outputs = 2; break;
    case DARWIN_FRAMEBUFFER_SWAP_BEGIN: inputs = 0; outputs = 1; break;
    case DARWIN_FRAMEBUFFER_SWAP_END: inputs = 0; outputs = 0; break;
    case DARWIN_FRAMEBUFFER_SWAP_WAIT: inputs = 3; outputs = 0; break;
    case DARWIN_FRAMEBUFFER_COPY_DISPLAYED_SURFACE: inputs = 1; outputs = 1; break;
    default: return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_UNSUPPORTED, NULL, 0);
    }
    if (request.scalar_count != inputs || request.output_scalars != outputs || request.output_size ||
        (request.selector != DARWIN_FRAMEBUFFER_SWAP_END && request.input_size))
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    struct { uint32_t size, count; uint64_t scalars_and_ool_size[3]; } body = {.count = outputs};
    size_t body_size = 2 * sizeof(uint32_t) + (outputs + 1) * sizeof(uint64_t);
    size_t reply_size = sizeof(DarwinMachStatusReply) + body_size;
    if (capacity < reply_size) return MACH_RECEIVE_TOO_LARGE;
    if (guest_memory_prefix(memory, (GuestAddress){address}, reply_size, GUEST_WRITE) != reply_size)
        return DARWIN_KERN_INVALID_ADDRESS;

    uint32_t status = 0, surface_port = 0;
    uint64_t scalars[3];
    memcpy(scalars, request.scalars, inputs * sizeof(uint64_t));
    switch (request.selector) {
    case DARWIN_FRAMEBUFFER_GET_DISPLAY_SIZE: {
        uint32_t dw = DARWIN_FRAMEBUFFER_WIDTH, dh = DARWIN_FRAMEBUFFER_HEIGHT;
        if (task->process->instance && task->process->instance->darwin_display_mode) {
            uint64_t mode = atomic_load(task->process->instance->darwin_display_mode);
            uint32_t mw = (uint32_t)(mode & 0xffffu), mh = (uint32_t)((mode >> 16) & 0xffffu);
            if (mw >= 320 && mw <= DARWIN_SURFACE_MAX_DIMENSION && mh >= 240 && mh <= DARWIN_SURFACE_MAX_DIMENSION) {
                dw = mw;
                dh = mh;
            }
        }
        body.scalars_and_ool_size[0] = dw;
        body.scalars_and_ool_size[1] = dh;
        break;
    }
    case DARWIN_FRAMEBUFFER_SWAP_BEGIN:
        if (port->framebuffer_pending_swap) status = DARWIN_IO_RETURN_BUSY;
        else if (port->framebuffer_completed_swap == UINT32_MAX) status = DARWIN_IO_RETURN_NO_RESOURCES;
        else body.scalars_and_ool_size[0] = port->framebuffer_completed_swap + 1;
        break;
    case DARWIN_FRAMEBUFFER_SWAP_END: {
        uint32_t surface = 0;
        status = darwin_iokit_framebuffer_swap(request.input, request.input_size, port->framebuffer_pending_swap, &surface);
        if (!status && surface) {
            status = kernel_darwin_scanout_present(task, surface);
            if (status && darwin && darwin->diag_log) {
                DarwinSurfaceLayout layout = {0};
                if (!kernel_darwin_surface_layout(task, surface, &layout))
                    darwin->diag_log("scanout_reject",
                                     ((int64_t)layout.width << 32) | layout.height,
                                     layout.pixel_format,
                                     ((int64_t)layout.bytes_per_element << 32) | layout.bytes_per_row);
                else
                    darwin->diag_log("scanout_reject", surface, status, 0);
            }
        }
        if (!status) {
            port->framebuffer_completed_swap = port->framebuffer_pending_swap;
            port->framebuffer_pending_swap = 0;
        }
        break;
    }
    case DARWIN_FRAMEBUFFER_SWAP_WAIT:
        if (!scalars[0] || scalars[0] > UINT32_MAX || scalars[1] > UINT32_MAX) status = DARWIN_IO_RETURN_BAD_ARGUMENT;
        else if (scalars[0] == port->framebuffer_pending_swap) status = DARWIN_IO_RETURN_BUSY;
        else if (scalars[0] > port->framebuffer_completed_swap) status = DARWIN_IO_RETURN_NOT_FOUND;
        break;
    case DARWIN_FRAMEBUFFER_COPY_DISPLAYED_SURFACE: {
        KernelObjectId surface;
        status = scalars[0] ? DARWIN_IO_RETURN_UNSUPPORTED : kernel_darwin_scanout_copy(task, &surface);
        if (!status) {
            Instance *instance = task->process->instance;
            surface_port = darwin_import_object_port(&task->process->darwin, instance, surface);
            kernel_object_put(instance->objects, surface);
            if (!surface_port) {
                kernel_instance_reap_darwin_backings(instance);
                status = DARWIN_IO_RETURN_NO_RESOURCES;
            }
            body.scalars_and_ool_size[0] = surface_port;
        }
        break;
    }
    }
    if (status) return darwin_iokit_reply(memory, address, capacity, header, status, NULL, 0);
    int result = darwin_iokit_reply(memory, address, capacity, header, 0, &body, body_size);
    if (!result && request.selector == DARWIN_FRAMEBUFFER_SWAP_BEGIN)
        port->framebuffer_pending_swap = (uint32_t)body.scalars_and_ool_size[0];
    if (result && surface_port) {
        const uint64_t drop[6] = {DARWIN_TASK_SELF, surface_port, 0, UINT32_MAX};
        darwin_port_mod_refs(&task->process->darwin, darwin, drop);
    }
    return result;
}

static int darwin_hid_client_rpc(KernelTask *task, DarwinPort *port, uint64_t address, uint32_t capacity,
                                 DarwinMachHeader header, uint32_t id, const uint8_t *args, size_t size) {
    const GuestMemory *memory = task->process->memory;
    if (id == DARWIN_IO_SERVICE_CLOSE && !size) {
        int result = darwin_iokit_reply(memory, address, capacity, header, 0, NULL, 0);
        if (!result) port->iokit_object = IO_CLOSED_CLIENT;
        return result;
    }
    if (id != DARWIN_IO_CONNECT_METHOD)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_UNSUPPORTED, NULL, 0);
    DarwinIOMethod request;
    if (!darwin_iokit_method(args, size, &request))
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    if (request.selector == 13 || request.selector == 14) { // CLIPBOARD_GET (13) / CLIPBOARD_SET (14)
        Instance *instance = task->process->instance;
        if (!instance || !instance->darwin_clipboard || !instance->processes)
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_NO_DEVICE, NULL, 0);
        KernelDarwinClipboard *cb = instance->darwin_clipboard;
        if (request.selector == 13) {
            if (request.scalar_count != 1 || request.input_size || request.output_scalars != 2 ||
                request.output_size > DARWIN_IO_INBAND_MAX)
                return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
            uint64_t prev = 0;
            memcpy(&prev, request.scalars, sizeof(prev));
            uint8_t out_body[4 + DARWIN_IO_INBAND_MAX + 4 + 16 + 8];
            uint32_t out_len = 0;
            uint64_t out_scalars[2] = {0, 0};
            uint32_t status = 0;
            kernel_ptable_lock_word(instance->processes, &cb->lock);
            uint64_t serial = atomic_load(&cb->serial);
            if (!serial || serial == prev) {
                status = DARWIN_IO_RETURN_NOT_FOUND;
            } else {
                out_len = cb->length;
                if (out_len > KERNEL_DARWIN_CLIPBOARD_MAX) out_len = KERNEL_DARWIN_CLIPBOARD_MAX;
                if (out_len > request.output_size) out_len = request.output_size;
                memcpy(out_body, &out_len, 4);
                if (out_len) memcpy(out_body + 4, cb->text, out_len);
                out_scalars[0] = serial;
                out_scalars[1] = cb->origin;
            }
            kernel_ptable_unlock_word(&cb->lock);
            if (status) return darwin_iokit_reply(memory, address, capacity, header, status, NULL, 0);
            size_t off = 4 + ((out_len + 3u) & ~3u);
            if (off > 4 + out_len) memset(out_body + 4 + out_len, 0, off - (4 + out_len));
            uint32_t sc = 2;
            memcpy(out_body + off, &sc, 4);
            memcpy(out_body + off + 4, out_scalars, 16);
            memset(out_body + off + 20, 0, 8);
            return darwin_iokit_reply(memory, address, capacity, header, 0, out_body, off + 28);
        }
        // CLIPBOARD_SET (14)
        if (request.scalar_count || request.input_size > KERNEL_DARWIN_CLIPBOARD_MAX ||
            request.output_size || request.output_scalars > 1)
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
        kernel_ptable_lock_word(instance->processes, &cb->lock);
        if (request.input_size) memcpy(cb->text, request.input, request.input_size);
        cb->length = request.input_size;
        cb->origin = 2; // guest
        uint64_t serial = atomic_load(&cb->serial) + 1;
        atomic_store(&cb->serial, serial);
        kernel_ptable_unlock_word(&cb->lock);
        struct { uint32_t size, sc; uint64_t val, ool; } body = {.sc = request.output_scalars, .val = serial};
        size_t bsz = request.output_scalars ? sizeof(body) : 16;
        return darwin_iokit_reply(memory, address, capacity, header, 0, &body, bsz);
    }
    if (request.input_size || request.output_scalars)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    int is_kbd = (port->iokit_object == IO_HID_KBD_CLIENT || port->iokit_object == IO_HID_KBD_OPEN_CLIENT);
    if (request.selector == DARWIN_HID_OPEN || request.selector == DARWIN_HID_CLOSE) {
        int opening = request.selector == DARWIN_HID_OPEN;
        uint64_t options = 0;
        if (opening && request.scalar_count == 1) memcpy(&options, request.scalars, sizeof(options));
        if (request.scalar_count != (uint32_t)opening || request.output_size || options)
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
        const uint32_t empty_output[4] = {0};
        int result = darwin_iokit_reply(memory, address, capacity, header, 0, empty_output, sizeof(empty_output));
        if (!result) {
            if (is_kbd) port->iokit_object = opening ? IO_HID_KBD_OPEN_CLIENT : IO_HID_KBD_CLIENT;
            else port->iokit_object = opening ? IO_HID_OPEN_CLIENT : IO_HID_CLIENT;
        }
        return result;
    }
    if (request.selector == DARWIN_HID_COPY_POINTER_REPORTS && !is_kbd) {
        if (port->iokit_object != IO_HID_OPEN_CLIENT)
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_NOT_OPEN, NULL, 0);
        if (request.scalar_count != 1 || request.output_size < sizeof(DarwinHIDPointerBatch))
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
        Instance *instance = task->process->instance;
        KernelDarwinDevices *devices = instance ? instance->darwin_devices : NULL;
        if (!devices)
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_NO_DEVICE, NULL, 0);
        uint64_t cursor;
        memcpy(&cursor, request.scalars, sizeof(cursor));
        uint64_t end = atomic_load(&devices->pointer_sequence);
        DarwinHIDPointerBatch batch = {0};
        // A new or lagging reader starts at the current state. Reserve one
        // slot for the producer, which writes before publishing its sequence.
        if (cursor > end || end - cursor >= KERNEL_DARWIN_POINTER_HISTORY) cursor = end - 1;
        uint64_t count = end - cursor;
        size_t limit = sizeof(batch.reports) / sizeof(batch.reports[0]);
        batch.count = count < limit ? count : limit;
        batch.sequence = cursor + batch.count;
        for (size_t i = 0; i < batch.count; ++i)
            batch.reports[i] = atomic_load(&devices->pointer_reports[(cursor + 1 + i) % KERNEL_DARWIN_POINTER_HISTORY]);
        if (atomic_load(&devices->pointer_sequence) - cursor >= KERNEL_DARWIN_POINTER_HISTORY)
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BUSY, NULL, 0);
        struct {
            uint32_t size;
            uint8_t data[sizeof(batch)];
            uint32_t scalar_count, ool_size[2];
        } body = {.size = sizeof(batch)};
        memcpy(body.data, &batch, sizeof(batch));
        return darwin_iokit_reply(memory, address, capacity, header, 0, &body, sizeof(body));
    }
    if (request.selector != DARWIN_HID_GET_REPORT)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_UNSUPPORTED, NULL, 0);
    uint32_t report_size = is_kbd ? 8u : 5u;
    uint64_t input[3];
    if (request.scalar_count != 3 || request.output_size < report_size)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    memcpy(input, request.scalars, sizeof(input));
    if (input[0] || input[1]) // Input report, default report ID.
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_UNSUPPORTED, NULL, 0);
    if (is_kbd ? (port->iokit_object != IO_HID_KBD_OPEN_CLIENT) : (port->iokit_object != IO_HID_OPEN_CLIENT))
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_NOT_OPEN, NULL, 0);
    Instance *instance = task->process->instance;
    if (is_kbd) {
        if (!instance || !instance->darwin_keyboard)
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_NO_DEVICE, NULL, 0);
        uint64_t report = atomic_load(instance->darwin_keyboard);
        struct {
            uint32_t size;
            uint8_t report[8];
            uint32_t scalar_count, ool_size[2];
        } body = {.size = 8};
        memcpy(body.report, &report, 8);
        return darwin_iokit_reply(memory, address, capacity, header, 0, &body, sizeof(body));
    }
    if (!instance || !instance->darwin_pointer)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_NO_DEVICE, NULL, 0);
    uint64_t pointer = atomic_load(instance->darwin_pointer);
    uint32_t out_len = request.output_size >= 7u ? 7u : 5u;
    const struct {
        uint32_t size;
        uint8_t report[8]; // MIG pads the inline report to four bytes.
        uint32_t scalar_count, ool_size[2];
    } body = {.size = out_len, .report = {
        (uint8_t)(pointer >> 32), (uint8_t)pointer, (uint8_t)(pointer >> 8),
        (uint8_t)(pointer >> 16), (uint8_t)(pointer >> 24),
        (uint8_t)(pointer >> 40), (uint8_t)(pointer >> 48), 0,
    }};
    return darwin_iokit_reply(memory, address, capacity, header, 0, &body, sizeof(body));
}

#pragma pack(push, 4)
typedef struct {
    DarwinMachHeader header;
    uint32_t descriptors;
    DarwinMachOolDescriptor properties;
    uint8_t ndr[8];
    uint64_t buffer_size;
    uint32_t ool_size;
    uint32_t trailer_type, trailer_size;
} DarwinIOPropertyReply;
#pragma pack(pop)

_Static_assert(sizeof(DarwinIOPropertyReply) == 72, "Darwin IOKit property reply");

static int darwin_iokit_method_struct_reply(const GuestMemory *memory, uint64_t address, uint32_t capacity,
                                          DarwinMachHeader header, const uint8_t *out_struct, size_t out_struct_size,
                                          const uint64_t *out_scalars, uint32_t out_scalar_count, uint64_t ool_written) {
    uint8_t body[1280] = {0};
    if (out_struct_size > 1024 || out_scalar_count > 16) return DARWIN_IO_RETURN_BAD_ARGUMENT;
    uint32_t sz = (uint32_t)out_struct_size;
    memcpy(body, &sz, 4);
    if (sz) memcpy(body + 4, out_struct, sz);
    size_t off = 4 + ((sz + 3u) & ~3u);
    memcpy(body + off, &out_scalar_count, 4);
    off += 4;
    if (out_scalar_count) {
        memcpy(body + off, out_scalars, out_scalar_count * sizeof(uint64_t));
        off += out_scalar_count * sizeof(uint64_t);
    }
    memcpy(body + off, &ool_written, sizeof(ool_written));
    off += sizeof(ool_written);
    return darwin_iokit_reply(memory, address, capacity, header, 0, body, off);
}

static int darwin_watchdog_client_rpc(KernelTask *task, DarwinPort *port, uint64_t address, uint32_t capacity,
                                      DarwinMachHeader header, uint32_t id, const uint8_t *args, size_t size) {
    const GuestMemory *memory = task->process->memory;
    if (id == DARWIN_IO_SERVICE_CLOSE && !size) {
        int result = darwin_iokit_reply(memory, address, capacity, header, 0, NULL, 0);
        if (!result) port->iokit_object = IO_CLOSED_CLIENT;
        return result;
    }
    if (id != DARWIN_IO_CONNECT_METHOD)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_UNSUPPORTED, NULL, 0);
    DarwinIOMethod request;
    if (!darwin_iokit_method(args, size, &request) || request.output_scalars > 16 || request.output_size > 1024)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    uint8_t out_struct[1024] = {0};
    size_t out_struct_size = 0;
    uint64_t out_scalars[16] = {0};
    uint32_t out_scalar_count = 0;
    uint32_t status = darwin_device_watchdog_call_method(&request, out_struct, sizeof(out_struct), &out_struct_size,
                                                         out_scalars, &out_scalar_count);
    if (status) return darwin_iokit_reply(memory, address, capacity, header, status, NULL, 0);
    return darwin_iokit_method_struct_reply(memory, address, capacity, header,
                                            out_struct, out_struct_size, out_scalars, out_scalar_count, 0);
}

static int darwin_boot_policy_client_rpc(KernelTask *task, DarwinPort *port, uint64_t address, uint32_t capacity,
                                        DarwinMachHeader header, uint32_t id, const uint8_t *args, size_t size) {
    const GuestMemory *memory = task->process->memory;
    if (id == DARWIN_IO_SERVICE_CLOSE && !size) {
        int result = darwin_iokit_reply(memory, address, capacity, header, 0, NULL, 0);
        if (!result) port->iokit_object = IO_CLOSED_CLIENT;
        return result;
    }
    if (id != DARWIN_IO_CONNECT_METHOD)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_UNSUPPORTED, NULL, 0);
    DarwinIOMethod request;
    uint64_t output_address = 0, output_capacity = 0;
    if (!darwin_iokit_method_output(args, size, &request, &output_address, &output_capacity) ||
        request.output_scalars > 16 || request.output_size > 1024 ||
        output_capacity > 65536 || (output_capacity && output_address > UINT64_MAX - output_capacity))
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    uint8_t out_struct[1024] = {0};
    size_t out_struct_size = 0;
    uint32_t status = darwin_device_boot_policy_call_method(&request, (size_t)output_capacity,
                                                           out_struct, sizeof(out_struct), &out_struct_size);
    if (status) return darwin_iokit_reply(memory, address, capacity, header, status, NULL, 0);
    uint64_t ool_written = 0;
    if (output_capacity) {
        if (out_struct_size > output_capacity ||
            (out_struct_size && guest_copy_out(memory, output_address, out_struct, out_struct_size)))
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
        ool_written = out_struct_size;
        out_struct_size = 0;
    }
    return darwin_iokit_method_struct_reply(memory, address, capacity, header,
                                            out_struct, out_struct_size, NULL, 0, ool_written);
}

static int darwin_endpoint_security_client_rpc(KernelTask *task, DarwinPort *port, uint64_t address,
                                               uint32_t capacity, DarwinMachHeader header, uint32_t id,
                                               const uint8_t *args, size_t size) {
    const GuestMemory *memory = task->process->memory;
    if (id == DARWIN_IO_SERVICE_CLOSE && !size) {
        int result = darwin_iokit_reply(memory, address, capacity, header, 0, NULL, 0);
        if (!result) port->iokit_object = IO_CLOSED_CLIENT;
        return result;
    }
    if (id != DARWIN_IO_CONNECT_METHOD)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_UNSUPPORTED, NULL, 0);
    DarwinIOMethod request;
    uint64_t output_address = 0, output_capacity = 0;
    if (!darwin_iokit_method_output(args, size, &request, &output_address, &output_capacity) ||
        request.output_scalars > 16 || request.output_size > 1024 ||
        output_capacity > 65536 || (output_capacity && output_address > UINT64_MAX - output_capacity))
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    uint64_t out_scalars[16] = {0};
    uint8_t out_struct[1024] = {0};
    size_t out_struct_size = request.output_size;
    uint64_t ool_written = 0;
    if (output_capacity) {
        size_t chunk = output_capacity > sizeof(out_struct) ? sizeof(out_struct) : (size_t)output_capacity;
        for (uint64_t off = 0; off < output_capacity; off += chunk) {
            size_t n = output_capacity - off < chunk ? (size_t)(output_capacity - off) : chunk;
            if (guest_copy_out(memory, output_address + off, out_struct, n))
                return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
        }
        ool_written = output_capacity;
        out_struct_size = 0;
    }
    return darwin_iokit_method_struct_reply(memory, address, capacity, header,
                                            out_struct, out_struct_size, out_scalars, request.output_scalars,
                                            ool_written);
}

static int darwin_smc_client_rpc(KernelTask *task, DarwinPort *port, uint64_t address, uint32_t capacity,
                                 DarwinMachHeader header, uint32_t id, const uint8_t *args, size_t size) {
    const GuestMemory *memory = task->process->memory;
    if (id == DARWIN_IO_SERVICE_CLOSE && !size) {
        int result = darwin_iokit_reply(memory, address, capacity, header, 0, NULL, 0);
        if (!result) port->iokit_object = IO_CLOSED_CLIENT;
        return result;
    }
    if (id != DARWIN_IO_CONNECT_METHOD)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_UNSUPPORTED, NULL, 0);
    DarwinIOMethod request;
    if (!darwin_iokit_method(args, size, &request) || request.output_scalars > 16 || request.output_size > 1024)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    uint8_t out_struct[1024] = {0};
    size_t out_struct_size = 0;
    uint64_t out_scalars[16] = {0};
    uint32_t out_scalar_count = 0;
    KernelDarwinDevices *dev = task->process->instance ? task->process->instance->darwin_devices : NULL;
    uint32_t status = darwin_device_smc_call_method(dev, &request, out_struct, sizeof(out_struct), &out_struct_size,
                                                    out_scalars, &out_scalar_count);
    if (status) return darwin_iokit_reply(memory, address, capacity, header, status, NULL, 0);
    uint8_t body[1280] = {0};
    uint32_t sz = (uint32_t)out_struct_size;
    memcpy(body, &sz, 4);
    if (sz) memcpy(body + 4, out_struct, sz);
    size_t off = 4 + ((sz + 3u) & ~3u);
    memcpy(body + off, &out_scalar_count, 4);
    off += 4;
    if (out_scalar_count) {
        memcpy(body + off, out_scalars, (size_t)out_scalar_count * sizeof(uint64_t));
        off += (size_t)out_scalar_count * sizeof(uint64_t);
    }
    off += 8;
    return darwin_iokit_reply(memory, address, capacity, header, 0, body, off);
}

static int darwin_backlight_client_rpc(KernelTask *task, DarwinPort *port, uint64_t address, uint32_t capacity,
                                       DarwinMachHeader header, uint32_t id, const uint8_t *args, size_t size) {
    const GuestMemory *memory = task->process->memory;
    if (id == DARWIN_IO_SERVICE_CLOSE && !size) {
        int result = darwin_iokit_reply(memory, address, capacity, header, 0, NULL, 0);
        if (!result) port->iokit_object = IO_CLOSED_CLIENT;
        return result;
    }
    if (id != DARWIN_IO_CONNECT_METHOD)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_UNSUPPORTED, NULL, 0);
    DarwinIOMethod request;
    if (!darwin_iokit_method(args, size, &request) || request.output_scalars > 16 || request.output_size > 1024)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    uint8_t out_struct[1024] = {0};
    size_t out_struct_size = 0;
    uint64_t out_scalars[16] = {0};
    uint32_t out_scalar_count = 0;
    KernelDarwinDevices *dev = task->process->instance ? task->process->instance->darwin_devices : NULL;
    uint32_t status = darwin_device_backlight_call_method(dev, &request, out_struct, sizeof(out_struct),
                                                          &out_struct_size, out_scalars, &out_scalar_count);
    if (status) return darwin_iokit_reply(memory, address, capacity, header, status, NULL, 0);
    uint8_t body[1280] = {0};
    uint32_t sz = (uint32_t)out_struct_size;
    memcpy(body, &sz, 4);
    if (sz) memcpy(body + 4, out_struct, sz);
    size_t off = 4 + ((sz + 3u) & ~3u);
    memcpy(body + off, &out_scalar_count, 4);
    off += 4;
    if (out_scalar_count) {
        memcpy(body + off, out_scalars, (size_t)out_scalar_count * sizeof(uint64_t));
        off += (size_t)out_scalar_count * sizeof(uint64_t);
    }
    off += 8;
    return darwin_iokit_reply(memory, address, capacity, header, 0, body, off);
}

static int darwin_virtio_sound_client_rpc(KernelTask *task, DarwinPort *port, uint64_t address, uint32_t capacity,
                                          DarwinMachHeader header, uint32_t id, const uint8_t *args, size_t size) {
    const GuestMemory *memory = task->process->memory;
    if (id == DARWIN_IO_SERVICE_CLOSE && !size) {
        int result = darwin_iokit_reply(memory, address, capacity, header, 0, NULL, 0);
        if (!result) port->iokit_object = IO_CLOSED_CLIENT;
        return result;
    }
    if (id != DARWIN_IO_CONNECT_METHOD)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_UNSUPPORTED, NULL, 0);
    DarwinIOMethod request;
    if (!darwin_iokit_method(args, size, &request) || request.output_scalars > 16 || request.output_size > 1024)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    KernelDarwinDevices *dev = task->process->instance ? task->process->instance->darwin_devices : NULL;
    const HostAudio *audio = task->process->instance ? kernel_audio_host(task->process->instance->audio) : NULL;
    uint8_t out_struct[1024] = {0};
    size_t out_struct_size = 0;
    uint64_t out_scalars[16] = {0};
    uint32_t out_scalar_count = 0;
    uint32_t status = darwin_device_virtio_sound_call_method(dev, audio, &request, out_struct, sizeof(out_struct),
                                                             &out_struct_size, out_scalars, &out_scalar_count);
    if (status) return darwin_iokit_reply(memory, address, capacity, header, status, NULL, 0);
    uint8_t body[1280] = {0};
    uint32_t sz = (uint32_t)out_struct_size;
    memcpy(body, &sz, 4);
    if (sz) memcpy(body + 4, out_struct, sz);
    size_t off = 4 + ((sz + 3u) & ~3u);
    memcpy(body + off, &out_scalar_count, 4);
    off += 4;
    if (out_scalar_count) {
        memcpy(body + off, out_scalars, (size_t)out_scalar_count * sizeof(uint64_t));
        off += (size_t)out_scalar_count * sizeof(uint64_t);
    }
    off += 8;
    return darwin_iokit_reply(memory, address, capacity, header, 0, body, off);
}

static int darwin_iokit_property_rpc(KernelTask *task, uint64_t address, uint32_t capacity,
                                     DarwinMachHeader header, unsigned object, const uint8_t *args, size_t arg_size,
                                     int dictionary) {
    const GuestMemory *memory = task->process->memory;
    KernelProcessTable *table = kernel_cred_table(task->process);
    int32_t pid = task->process->pid;
    const KernelDarwinDevices *dev = task->process->instance ? task->process->instance->darwin_devices : NULL;
    DarwinIOProperty nvram_props[40];
    DarwinIOProperty dynamic_prop = {0};
    DarwinDevicePropertyTable ptable = darwin_iokit_entry_properties(object);
    const DarwinIOProperty *properties = ptable.properties;
    size_t count = ptable.count;
    if (dictionary && object == IO_NVRAM) {
        count = darwin_device_nvram_list(dev, nvram_props, sizeof(nvram_props) / sizeof(nvram_props[0]));
        properties = nvram_props;
    }
    uint32_t status = 0;
    struct { uint64_t address, size; } buffer;
    if (!dictionary) {
        const char *plane = darwin_iokit_read_string(&args, &arg_size, DARWIN_IO_NAME_MAX);
        const char *key = darwin_iokit_read_string(&args, &arg_size, DARWIN_IO_NAME_MAX);
        uint32_t options;
        if (!plane || !key || arg_size != sizeof(options) + sizeof(buffer)) {
            status = DARWIN_IO_RETURN_BAD_ARGUMENT;
        } else if (kernel_ptable_darwin_sandbox_iokit_property(table, pid, key)) {
            status = DARWIN_IO_RETURN_NOT_PERMITTED;
        } else {
            memcpy(&options, args, sizeof(options));
            args += sizeof(options);
            arg_size -= sizeof(options);
            properties = darwin_iokit_search_property(dev, object, key, darwin_iokit_plane(plane), options, &dynamic_prop);
            status = properties ? 0 : DARWIN_IO_RETURN_NOT_FOUND;
            count = 1;
        }
    }
    if (!status && arg_size != sizeof(buffer)) status = DARWIN_IO_RETURN_BAD_ARGUMENT;
    if (status) return darwin_iokit_reply(memory, address, capacity, header, status, NULL, 0);

    // The registry's property lists are fixed. A dictionary exposes only the permitted keys.
    DarwinIOProperty visible[dictionary && count ? count : 1];
    if (dictionary) {
        size_t allowed = 0;
        for (size_t i = 0; i < count; ++i)
            if (!kernel_ptable_darwin_sandbox_iokit_property(table, pid, properties[i].key)) {
                visible[allowed] = properties[i];
                darwin_iokit_resolve_property(dev, object, &visible[allowed]);
                ++allowed;
            }
        properties = visible;
        count = allowed;
    }
    uint8_t data[DARWIN_IO_INBAND_MAX];
    uint32_t size = (uint32_t)darwin_iokit_properties(data, sizeof(data), properties, count, dictionary);
    if (!size) return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_NO_MEMORY, NULL, 0);
    if (capacity < sizeof(DarwinIOPropertyReply)) return 0x10004004; // MACH_RCV_TOO_LARGE
    memcpy(&buffer, args, sizeof(buffer));
    DarwinIOPropertyReply reply = {
        .header = header, .descriptors = 1, .properties = {.type = 1}, .ndr = {[4] = 1}, .trailer_size = 8,
    };
    reply.header.bits |= 0x80000000u; // MACH_MSGH_BITS_COMPLEX
    reply.header.size = offsetof(DarwinIOPropertyReply, trailer_type);
    uint64_t mapping = 0;
    if (buffer.address && size <= buffer.size) {
        if (guest_copy_out(memory, buffer.address, data, size))
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_VM_ERROR, NULL, 0);
        reply.buffer_size = size;
    } else {
        GuestSyscall map = {.number = 222, .args = {0, size, 3, 2 | LINUX_MAP_ANONYMOUS, UINT64_MAX, 0}};
        int64_t base = kernel_darwin_linux_syscall(task, &map).value;
        if (base < 0)
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_NO_MEMORY, NULL, 0);
        mapping = (uint64_t)base;
        if (guest_copy_out(memory, mapping, data, size)) {
            darwin_mach_unmap(task, mapping, size);
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_VM_ERROR, NULL, 0);
        }
        reply.properties.address = mapping;
        reply.properties.deallocate = 1;
        reply.properties.size = reply.ool_size = size;
    }
    if (!guest_copy_out(memory, address, &reply, sizeof(reply))) return DARWIN_KERN_SUCCESS;
    if (mapping) darwin_mach_unmap(task, mapping, size);
    return DARWIN_KERN_INVALID_ADDRESS;
}

static uint64_t darwin_iokit_select(KernelTask *task, const DarwinIOSelector *match) {
    uint64_t matches = 0;
    if (match->unmatched) return 0;
    const KernelDarwinDevices *devices = task->process->instance ? task->process->instance->darwin_devices : NULL;
    if (*match->property_exists && kernel_ptable_darwin_sandbox_iokit_property(
            kernel_cred_table(task->process), task->process->pid, match->property_exists)) return 0;
    for (uint32_t p = 0; p < match->prop_count; ++p)
        if (kernel_ptable_darwin_sandbox_iokit_property(kernel_cred_table(task->process),
                                                        task->process->pid, match->props[p].key)) return 0;
    for (unsigned object = IO_PLATFORM; object < IO_REGISTRY_END; ++object) {
        const DarwinRegistryEntry *entry = &darwin_io_registry[object];
        if (match->entry_id && ((UINT64_C(1) << 32) | (uint64_t)object) != match->entry_id) continue;
        if (*match->provider_class && !darwin_iokit_conforms(object, match->provider_class)) continue;
        if (*match->name && strcmp(match->name, entry->name)) continue;
        DarwinIOProperty dynamic_prop = {0};
        if (*match->property_exists && !darwin_iokit_find_property(devices, object, match->property_exists, &dynamic_prop))
            continue;
        if (*match->resource && (object != IO_RESOURCES || !darwin_iokit_find_property(NULL, object, match->resource, &dynamic_prop))) continue;
        int props_ok = 1;
        for (uint32_t p = 0; p < match->prop_count; ++p) {
            // Only platform identity is immutable per instance. Other selectors
            // continue to match the device defaults, not unsynchronized mutable state.
            const DarwinIOProperty *prop = darwin_iokit_find_property(object == IO_PLATFORM ? devices : NULL,
                                                                       object, match->props[p].key, &dynamic_prop);
            if (!prop) { props_ok = 0; break; }
            if (match->props[p].type == DARWIN_IO_PROPERTY_BOOL) {
                if ((prop->type != DARWIN_IO_PROPERTY_BOOL && prop->type != DARWIN_IO_PROPERTY_NUMBER) || !prop->value ||
                    ((*(const uint64_t *)prop->value != 0) != (match->props[p].number != 0))) { props_ok = 0; break; }
            } else if (match->props[p].type == DARWIN_IO_PROPERTY_NUMBER) {
                if (prop->type != DARWIN_IO_PROPERTY_NUMBER || !prop->value ||
                    *(const uint64_t *)prop->value != match->props[p].number) { props_ok = 0; break; }
            } else if (match->props[p].type == DARWIN_IO_PROPERTY_STRING) {
                size_t slen = strlen(match->props[p].string);
                if (prop->type != DARWIN_IO_PROPERTY_STRING || !prop->value ||
                    prop->size != slen || memcmp(prop->value, match->props[p].string, slen)) { props_ok = 0; break; }
            } else {
                props_ok = 0;
                break;
            }
        }
        if (!props_ok) continue;
        matches |= IO_ENTRY_BIT(object);
    }
    return matches;
}

// IOParentMatch is a strict ancestor test in the service plane. A provider
// may be several levels up, and a service can have more than one parent.
static int darwin_iokit_has_parent(unsigned object, uint64_t providers) {
    uint64_t seen = IO_ENTRY_BIT(object);
    uint64_t pending = darwin_io_registry[object].planes[IO_SERVICE_PLANE].parents;
    while (pending & ~seen) {
        unsigned parent = darwin_iokit_first_entry(pending & ~seen);
        if (!parent) break;
        if (providers & IO_ENTRY_BIT(parent)) return 1;
        seen |= IO_ENTRY_BIT(parent);
        pending |= darwin_io_registry[parent].planes[IO_SERVICE_PLANE].parents;
    }
    return 0;
}

// A class lookup with no matching instance can be an optional capability
// probe. Record it separately from failures to decode the match dictionary.
static void darwin_iokit_record_miss(DarwinAbiState *state, const char *provider) {
    if (!*provider) return;
    for (unsigned i = 0; i < DARWIN_IO_MISSES; ++i) {
        DarwinIOMiss *miss = &state->io_misses[i];
        if (!strcmp(miss->provider, provider)) {
            ++miss->count;
            return;
        }
    }
    size_t n = 0;
    for (; provider[n]; ++n) {
        unsigned char c = provider[n];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '_')) return;
    }
    DarwinIOMiss *miss = &state->io_misses[state->io_miss_next++ % DARWIN_IO_MISSES];
    memcpy(miss->provider, provider, n + 1);
    miss->count = 1;
}

static int darwin_iokit_matching_entries(KernelTask *task, const uint8_t *bytes, uint32_t length,
                                         int flat_properties, uint64_t *matches) {
    DarwinIOMatch match;
    if (!darwin_iokit_match(bytes, length, &match, flat_properties)) return 0;
    *matches = darwin_iokit_select(task, &match.service);
    if (*matches && match.parent.present) {
        uint64_t providers = darwin_iokit_select(task, &match.parent);
        for (unsigned object = IO_PLATFORM; object < IO_REGISTRY_END; ++object) {
            if ((*matches & IO_ENTRY_BIT(object)) && !darwin_iokit_has_parent(object, providers))
                *matches &= ~IO_ENTRY_BIT(object);
        }
    }
    if (!*matches && !flat_properties)
        darwin_iokit_record_miss(&task->process->darwin, match.service.provider_class);
    return 1;
}

static int darwin_iokit_matching_notification(KernelTask *task, uint64_t address, uint32_t capacity,
                                            DarwinMachHeader header, const uint8_t *args, size_t size) {
    typedef struct {
        DarwinMachHeader header;
        uint32_t descriptors;
        DarwinMachPortDescriptor wake;
        uint8_t ndr[8];
    } NotificationRequest;
    _Static_assert(sizeof(NotificationRequest) == 48, "IOKit matching notification header");
    const GuestMemory *memory = task->process->memory;
    if (size < sizeof(NotificationRequest)) return DARWIN_KERN_INVALID_ARGUMENT;
    NotificationRequest request;
    memcpy(&request, args, sizeof(request));
    if (!(request.header.bits & 0x80000000u) || request.descriptors != 1 || request.wake.type ||
        request.wake.disposition != MACH_MAKE_SEND ||
        !kernel_darwin_receive_port(&task->process->darwin, request.wake.name) ||
        memcmp(request.ndr, darwin_iokit_ndr, sizeof(request.ndr))) return DARWIN_KERN_INVALID_ARGUMENT;
    args += sizeof(request);
    size -= sizeof(request);
    const char *kind = darwin_iokit_read_string(&args, &size, DARWIN_IO_NAME_MAX);
    if (!kind || size < 8) return DARWIN_KERN_INVALID_ARGUMENT;
    uint32_t match_size, refs;
    memcpy(&match_size, args, sizeof(match_size));
    if (match_size > DARWIN_IO_INBAND_MAX) return DARWIN_KERN_INVALID_ARGUMENT;
    size_t padded = (match_size + 3u) & ~3u;
    if (padded > size - 8) return DARWIN_KERN_INVALID_ARGUMENT;
    memcpy(&refs, args + 4 + padded, sizeof(refs));
    if (refs > 8 || size - padded - 8 != refs * sizeof(uint64_t)) return DARWIN_KERN_INVALID_ARGUMENT;

    uint64_t matches = 0;
    const int is_terminate = !strcmp(kind, "IOServiceTerminate") || !strcmp(kind, "IOServiceWillTerminate");
    if ((!is_terminate && strcmp(kind, "IOServiceFirstMatch") && strcmp(kind, "IOServiceMatched") &&
         strcmp(kind, "IOServicePublish") && strcmp(kind, "IOServiceFirstPublish")) ||
        !darwin_iokit_matching_entries(task, args + 4, match_size, 0, &matches))
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_UNSUPPORTED, NULL, 0);
    if (is_terminate) matches = 0;
    // A fixed registry has only the initially matched services to drain.
    return darwin_iokit_port_reply(task, NULL, address, capacity, header, IO_ITERATOR, matches);
}

static int darwin_iokit_interest_notification(KernelTask *task, uint64_t address, uint32_t capacity,
                                              DarwinMachHeader header, const uint8_t *args, size_t size) {
    typedef struct {
        DarwinMachHeader header;
        uint32_t descriptors;
        DarwinMachPortDescriptor wake;
        uint8_t ndr[8];
    } NotificationRequest;
    _Static_assert(sizeof(NotificationRequest) == 48, "IOKit interest notification header");
    if (size < sizeof(NotificationRequest)) return DARWIN_KERN_INVALID_ARGUMENT;
    NotificationRequest request;
    memcpy(&request, args, sizeof(request));
    if (!(request.header.bits & 0x80000000u) || request.descriptors != 1 || request.wake.type ||
        request.wake.disposition != MACH_MAKE_SEND ||
        !kernel_darwin_receive_port(&task->process->darwin, request.wake.name) ||
        memcmp(request.ndr, darwin_iokit_ndr, sizeof(request.ndr))) return DARWIN_KERN_INVALID_ARGUMENT;
    args += sizeof(request);
    size -= sizeof(request);
    const char *interest = darwin_iokit_read_string(&args, &size, DARWIN_IO_NAME_MAX);
    if (!interest || size < 4) return DARWIN_KERN_INVALID_ARGUMENT;
    uint32_t refs;
    memcpy(&refs, args, sizeof(refs));
    if (refs > 8 || size - 4 != refs * sizeof(uint64_t)) return DARWIN_KERN_INVALID_ARGUMENT;
    // VMIA does not synthesize sleep/wake power transitions; return a valid notifier object.
    return darwin_iokit_port_reply(task, NULL, address, capacity, header, IO_ITERATOR, 0);
}

static void darwin_hid_queue_push(KernelTask *task, const DarwinHost *darwin, int idx,
                                  const void *data, uint32_t len) {
    DarwinAbiState *state = &task->process->darwin;
    const GuestMemory *memory = task->process->memory;
    uint64_t base = state->hid_queues[idx].queue_addr;
    uint32_t qsize = state->hid_queues[idx].queue_size;
    if (!base || !qsize || !len) return;
    uint32_t head = 0, tail = 0;
    if (guest_copy_in(memory, base + 4, &head, 4) || guest_copy_in(memory, base + 8, &tail, 4)) return;
    if (head >= qsize || tail >= qsize) return;
    uint32_t entry_size = 4u + ((len + 3u) & ~3u);
    uint32_t write_off = tail;
    uint32_t new_tail = tail + entry_size;
    if (tail >= head) {
        if (qsize - tail < entry_size) {
            if (head <= entry_size) return; // queue full
            uint32_t zero = 0;
            (void)guest_copy_out(memory, base + 12 + tail, &zero, 4);
            write_off = 0;
            new_tail = entry_size;
        } else if (new_tail == qsize) {
            if (head == 0) return; // queue full
            new_tail = 0;
        }
    } else {
        if (head - tail <= entry_size) return; // queue full
    }
    if (guest_copy_out(memory, base + 12 + write_off, &len, 4) ||
        guest_copy_out(memory, base + 12 + write_off + 4, data, len) ||
        guest_copy_out(memory, base + 8, &new_tail, 4))
        return;
    uint32_t wake_name = state->hid_queues[idx].wake_port;
    if (!wake_name) return;
    DarwinPort *target = kernel_darwin_receive_port(state, wake_name);
    if (!target) return;
    DarwinMachPacket *packet = calloc(1, sizeof(*packet));
    if (!packet) return;
    packet->header = (DarwinMachHeader){
        .bits = MACH_COPY_SEND << 8,
        .size = sizeof(DarwinMachHeader),
        .local_port = target->name,
        .id = 0,
    };
    darwin_mach_enqueue(task, darwin, target, packet);
}

static void darwin_hid_emit_keyboard(KernelTask *task, const DarwinHost *darwin,
                                     uint64_t ts, uint16_t usage, uint32_t down) {
    uint8_t ev[60];
    memset(ev, 0, sizeof(ev));
    uint32_t opts = 1, count = 1, sz = 0x20, type = 3, press = down ? 1u : 0u;
    uint16_t page = 0x07;
    uint64_t sender = (UINT64_C(1) << 32) | (uint64_t)IO_KEYBOARD;
    memcpy(ev + 0x00, &ts, 8);
    memcpy(ev + 0x08, &sender, 8);
    memcpy(ev + 0x10, &opts, 4);
    memcpy(ev + 0x18, &count, 4);
    memcpy(ev + 0x1c, &sz, 4);
    memcpy(ev + 0x20, &type, 4);
    memcpy(ev + 0x24, &opts, 4);
    memcpy(ev + 0x2c, &page, 2);
    memcpy(ev + 0x2e, &usage, 2);
    memcpy(ev + 0x30, &down, 4);
    memcpy(ev + 0x38, &press, 4);
    darwin_hid_queue_push(task, darwin, 1, ev, sizeof(ev));
}

static void darwin_hid_emit_consumer_key(KernelTask *task, const DarwinHost *darwin,
                                         uint64_t ts, uint16_t page, uint16_t usage, uint32_t down) {
    DarwinAbiState *state = &task->process->darwin;
    int idx = state->hid_queues[2].queue_addr ? 2 : 1;
    if (!state->hid_queues[idx].queue_addr) return;
    uint8_t ev[60];
    memset(ev, 0, sizeof(ev));
    uint32_t opts = 1, count = 1, sz = 0x20, type = 3, press = down ? 1u : 0u;
    uint64_t sender = (UINT64_C(1) << 32) | (uint64_t)(idx == 2 ? IO_MEDIA_KEYS : IO_KEYBOARD);
    memcpy(ev + 0x00, &ts, 8);
    memcpy(ev + 0x08, &sender, 8);
    memcpy(ev + 0x10, &opts, 4);
    memcpy(ev + 0x18, &count, 4);
    memcpy(ev + 0x1c, &sz, 4);
    memcpy(ev + 0x20, &type, 4);
    memcpy(ev + 0x24, &opts, 4);
    memcpy(ev + 0x2c, &page, 2);
    memcpy(ev + 0x2e, &usage, 2);
    memcpy(ev + 0x30, &down, 4);
    memcpy(ev + 0x38, &press, 4);
    darwin_hid_queue_push(task, darwin, idx, ev, sizeof(ev));
}

static void darwin_hid_emit_scroll_precise(KernelTask *task, const DarwinHost *darwin,
                                           uint64_t ts, int32_t sx, int32_t sy, uint32_t flags) {
    if (!task->process->darwin.hid_queues[0].queue_addr) return;
    uint8_t ev[56];
    memset(ev, 0, sizeof(ev));
    uint32_t phase = flags & 0xffu;
    uint32_t momentum = (flags >> 8) & 0xffu;
    int is_pixel = (flags & (1u << 16)) != 0;
    uint32_t ev_opts = is_pixel ? 0x00010000u : 0x00000001u;
    uint32_t data_opts = (is_pixel ? 0x00010004u : 0x00000001u) | (phase << 24);
    if (momentum == 1u) data_opts |= 0x00020000u;      // momentum begin
    else if (momentum == 2u) data_opts |= 0x00040000u; // momentum continue
    else if (momentum == 3u) data_opts |= 0x00080000u; // momentum end
    uint32_t count = 1, sz = 0x1c, stype = 6;
    uint64_t sender = (UINT64_C(1) << 32) | (uint64_t)IO_POINTER;
    memcpy(ev + 0x00, &ts, 8);
    memcpy(ev + 0x08, &sender, 8);
    memcpy(ev + 0x10, &ev_opts, 4);
    memcpy(ev + 0x18, &count, 4);
    memcpy(ev + 0x1c, &sz, 4);
    memcpy(ev + 0x20, &stype, 4);
    memcpy(ev + 0x24, &data_opts, 4);
    memcpy(ev + 0x2c, &sx, 4);
    memcpy(ev + 0x30, &sy, 4);
    darwin_hid_queue_push(task, darwin, 0, ev, sizeof(ev));
}

static void darwin_hid_emit_scale(KernelTask *task, const DarwinHost *darwin,
                                  uint64_t ts, int32_t scale_x, uint32_t phase) {
    if (!task->process->darwin.hid_queues[0].queue_addr) return;
    uint8_t ev[56];
    memset(ev, 0, sizeof(ev));
    uint32_t count = 1, sz = 0x1c, stype = 7, data_opts = (phase & 0xffu) << 24;
    uint64_t sender = (UINT64_C(1) << 32) | (uint64_t)IO_POINTER;
    memcpy(ev + 0x00, &ts, 8);
    memcpy(ev + 0x08, &sender, 8);
    memcpy(ev + 0x18, &count, 4);
    memcpy(ev + 0x1c, &sz, 4);
    memcpy(ev + 0x20, &stype, 4);
    memcpy(ev + 0x24, &data_opts, 4);
    memcpy(ev + 0x2c, &scale_x, 4);
    darwin_hid_queue_push(task, darwin, 0, ev, sizeof(ev));
}

static void darwin_hid_emit_rotation(KernelTask *task, const DarwinHost *darwin,
                                     uint64_t ts, int32_t rot_z, uint32_t phase) {
    if (!task->process->darwin.hid_queues[0].queue_addr) return;
    uint8_t ev[56];
    memset(ev, 0, sizeof(ev));
    uint32_t count = 1, sz = 0x1c, stype = 5, data_opts = (phase & 0xffu) << 24;
    uint64_t sender = (UINT64_C(1) << 32) | (uint64_t)IO_POINTER;
    memcpy(ev + 0x00, &ts, 8);
    memcpy(ev + 0x08, &sender, 8);
    memcpy(ev + 0x18, &count, 4);
    memcpy(ev + 0x1c, &sz, 4);
    memcpy(ev + 0x20, &stype, 4);
    memcpy(ev + 0x24, &data_opts, 4);
    memcpy(ev + 0x34, &rot_z, 4);
    darwin_hid_queue_push(task, darwin, 0, ev, sizeof(ev));
}

static void darwin_hid_emit_swipe(KernelTask *task, const DarwinHost *darwin,
                                  uint64_t ts, uint32_t mask, int32_t progress, uint32_t flags) {
    if (!task->process->darwin.hid_queues[0].queue_addr) return;
    uint8_t ev[68];
    memset(ev, 0, sizeof(ev));
    int is_dock = (flags & (1u << 16)) != 0;
    uint32_t count = 1, sz = 0x28, stype = is_dock ? 23u : 16u;
    uint32_t data_opts = (flags & 0xffu) << 24;
    uint32_t flavor = is_dock ? 0x00030000u : 0x00050000u;
    uint64_t sender = (UINT64_C(1) << 32) | (uint64_t)IO_POINTER;
    memcpy(ev + 0x00, &ts, 8);
    memcpy(ev + 0x08, &sender, 8);
    memcpy(ev + 0x18, &count, 4);
    memcpy(ev + 0x1c, &sz, 4);
    memcpy(ev + 0x20, &stype, 4);
    memcpy(ev + 0x24, &data_opts, 4);
    memcpy(ev + 0x38, &mask, 4);
    memcpy(ev + 0x3c, &flavor, 4);
    memcpy(ev + 0x40, &progress, 4);
    darwin_hid_queue_push(task, darwin, 0, ev, sizeof(ev));
}

static void darwin_hid_emit_zoom_toggle(KernelTask *task, const DarwinHost *darwin, uint64_t ts) {
    if (!task->process->darwin.hid_queues[0].queue_addr) return;
    uint8_t ev[44];
    memset(ev, 0, sizeof(ev));
    uint32_t count = 1, sz = 0x10, stype = 22;
    uint64_t sender = (UINT64_C(1) << 32) | (uint64_t)IO_POINTER;
    memcpy(ev + 0x00, &ts, 8);
    memcpy(ev + 0x08, &sender, 8);
    memcpy(ev + 0x18, &count, 4);
    memcpy(ev + 0x1c, &sz, 4);
    memcpy(ev + 0x20, &stype, 4);
    darwin_hid_queue_push(task, darwin, 0, ev, sizeof(ev));
}

static void darwin_hid_poll(KernelTask *task, const DarwinHost *darwin) {
    DarwinAbiState *state = &task->process->darwin;
    Instance *instance = task->process->instance;
    if (!instance) return;
    uint64_t ts = darwin && darwin->absolute_ticks ? darwin->absolute_ticks() : (uint64_t)kernel_clock_monotonic_ns();
    if (state->hid_queues[0].queue_addr && instance->darwin_pointer) {
        uint64_t raw = atomic_load(instance->darwin_pointer);
        if (!state->hid_queues[0].has_last) {
            state->hid_queues[0].last_raw = raw;
            state->hid_queues[0].has_last = 1;
        } else if (raw != state->hid_queues[0].last_raw) {
            uint64_t prev = state->hid_queues[0].last_raw;
            state->hid_queues[0].last_raw = raw;
            uint32_t x = (uint32_t)(raw & 0xffffu), y = (uint32_t)((raw >> 16) & 0xffffu);
            uint32_t px = (uint32_t)(prev & 0xffffu), py = (uint32_t)((prev >> 16) & 0xffffu);
            uint32_t btn = (uint32_t)((raw >> 32) & 7u), pbtn = (uint32_t)((prev >> 32) & 7u);
            int8_t dv = (int8_t)((uint8_t)(raw >> 40) - (uint8_t)(prev >> 40));
            int8_t dh = (int8_t)((uint8_t)(raw >> 48) - (uint8_t)(prev >> 48));
            int32_t dx = (int32_t)((((int64_t)x - (int64_t)px) * DARWIN_FRAMEBUFFER_WIDTH * 65536) /
                                   DARWIN_HID_POINTER_AXIS_MAX);
            int32_t dy = (int32_t)((((int64_t)y - (int64_t)py) * DARWIN_FRAMEBUFFER_HEIGHT * 65536) /
                                   DARWIN_HID_POINTER_AXIS_MAX);
            if (dx || dy || btn != pbtn) {
                uint8_t ev[108];
                memset(ev, 0, sizeof(ev));
                uint32_t opts = 1, bopts = 1, sz = 0x20, ptype = 17, btype = 2;
                int has_btn = (btn != 0 || pbtn != 0);
                uint32_t count = has_btn ? 2u : 1u;
                uint64_t sender = (UINT64_C(1) << 32) | (uint64_t)IO_POINTER;
                memcpy(ev + 0x00, &ts, 8);
                memcpy(ev + 0x08, &sender, 8);
                memcpy(ev + 0x10, &opts, 4);
                memcpy(ev + 0x18, &count, 4);
                memcpy(ev + 0x1c, &sz, 4);
                memcpy(ev + 0x20, &ptype, 4);
                memcpy(ev + 0x24, &opts, 4);
                memcpy(ev + 0x2c, &dx, 4);
                memcpy(ev + 0x30, &dy, 4);
                memcpy(ev + 0x38, &btn, 4);
                if (has_btn) {
                    uint32_t pressure = btn ? 0x00010000u : 0u;
                    uint32_t bstate = btn ? 1u : 0u;
                    memcpy(ev + 0x3c, &sz, 4);
                    memcpy(ev + 0x40, &btype, 4);
                    memcpy(ev + 0x44, &bopts, 4);
                    ev[0x48] = 1; // depth = 1
                    memcpy(ev + 0x4c, &btn, 4);
                    memcpy(ev + 0x50, &pressure, 4);
                    ev[0x54] = ((btn | pbtn) & 2u) ? 2 : 1;
                    ev[0x55] = btn ? 1 : 0;
                    memcpy(ev + 0x58, &bstate, 4);
                    darwin_hid_queue_push(task, darwin, 0, ev, 108);
                } else {
                    darwin_hid_queue_push(task, darwin, 0, ev, 76);
                }
            }
            if (dv || dh) {
                uint8_t ev[56];
                memset(ev, 0, sizeof(ev));
                uint32_t opts = 1, count = 1, sz = 0x1c, stype = 6;
                int32_t sx = (int32_t)dh * 65536, sy = (int32_t)dv * 65536;
                uint64_t sender = (UINT64_C(1) << 32) | (uint64_t)IO_POINTER;
                memcpy(ev + 0x00, &ts, 8);
                memcpy(ev + 0x08, &sender, 8);
                memcpy(ev + 0x10, &opts, 4);
                memcpy(ev + 0x18, &count, 4);
                memcpy(ev + 0x1c, &sz, 4);
                memcpy(ev + 0x20, &stype, 4);
                memcpy(ev + 0x24, &opts, 4);
                memcpy(ev + 0x2c, &sx, 4);
                memcpy(ev + 0x30, &sy, 4);
                darwin_hid_queue_push(task, darwin, 0, ev, sizeof(ev));
            }
        }
    }
    if (state->hid_queues[1].queue_addr && instance->darwin_keyboard) {
        uint64_t raw = atomic_load(instance->darwin_keyboard);
        if (raw != state->hid_queues[1].last_raw) {
            uint8_t prev[8], cur[8];
            memcpy(prev, &state->hid_queues[1].last_raw, 8);
            memcpy(cur, &raw, 8);
            state->hid_queues[1].last_raw = raw;
            uint8_t mod_diff = prev[0] ^ cur[0];
            for (unsigned b = 0; b < 8; ++b) {
                if (mod_diff & (1u << b))
                    darwin_hid_emit_keyboard(task, darwin, ts, (uint16_t)(0xe0u + b), (cur[0] >> b) & 1u);
            }
            for (int i = 2; i < 8; ++i) {
                if (!prev[i]) continue;
                int still = 0;
                for (int j = 2; j < 8; ++j) if (cur[j] == prev[i]) { still = 1; break; }
                if (!still) darwin_hid_emit_keyboard(task, darwin, ts, prev[i], 0);
            }
            for (int i = 2; i < 8; ++i) {
                if (!cur[i]) continue;
                int was = 0;
                for (int j = 2; j < 8; ++j) if (prev[j] == cur[i]) { was = 1; break; }
                if (!was) darwin_hid_emit_keyboard(task, darwin, ts, cur[i], 1);
            }
        }
    }
    KernelDarwinDevices *devices = instance->darwin_devices;
    if (devices && (state->hid_queues[0].queue_addr || state->hid_queues[1].queue_addr || state->hid_queues[2].queue_addr)) {
        uint64_t seq = atomic_load_explicit(&devices->hid_event_seq, memory_order_acquire);
        if (!state->hid_event_cursor_init) {
            state->hid_event_cursor = seq;
            state->hid_event_cursor_init = 1;
        } else if (seq > state->hid_event_cursor) {
            if (seq - state->hid_event_cursor > KERNEL_DARWIN_HID_RING_SIZE)
                state->hid_event_cursor = seq - KERNEL_DARWIN_HID_RING_SIZE;
            while (state->hid_event_cursor < seq) {
                uint64_t next = ++state->hid_event_cursor;
                KernelDarwinHidEvent ev = devices->hid_events[next % KERNEL_DARWIN_HID_RING_SIZE];
                switch (ev.kind) {
                case KERNEL_DARWIN_HID_EV_SCROLL:
                    darwin_hid_emit_scroll_precise(task, darwin, ts, ev.x, ev.y, ev.flags);
                    break;
                case KERNEL_DARWIN_HID_EV_SCALE:
                    darwin_hid_emit_scale(task, darwin, ts, ev.x, ev.flags & 0xffu);
                    break;
                case KERNEL_DARWIN_HID_EV_ROTATION:
                    darwin_hid_emit_rotation(task, darwin, ts, ev.y, ev.flags & 0xffu);
                    break;
                case KERNEL_DARWIN_HID_EV_SWIPE:
                    darwin_hid_emit_swipe(task, darwin, ts, (uint32_t)ev.z, ev.x, ev.flags);
                    break;
                case KERNEL_DARWIN_HID_EV_ZOOM_TOGGLE:
                    darwin_hid_emit_zoom_toggle(task, darwin, ts);
                    break;
                case KERNEL_DARWIN_HID_EV_CONSUMER_KEY:
                    darwin_hid_emit_consumer_key(task, darwin, ts, (uint16_t)ev.x, (uint16_t)ev.y, ev.flags ? 1u : 0u);
                    break;
                default:
                    break;
                }
            }
        }
    }
}

static int darwin_hid_system_client_rpc(KernelTask *task, DarwinPort *port, uint64_t address, uint32_t capacity,
                                        DarwinMachHeader header, uint32_t id, const uint8_t *args, size_t size) {
    const GuestMemory *memory = task->process->memory;
    if (id == DARWIN_IO_SERVICE_CLOSE && !size) {
        int result = darwin_iokit_reply(memory, address, capacity, header, 0, NULL, 0);
        if (!result) port->iokit_object = IO_CLOSED_CLIENT;
        return result;
    }
    if (id != DARWIN_IO_CONNECT_METHOD)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_UNSUPPORTED, NULL, 0);
    DarwinIOMethod request;
    if (!darwin_iokit_method(args, size, &request))
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    if ((port->iokit_object == IO_HID_EVENT_POINTER_CLIENT || port->iokit_object == IO_HID_EVENT_KBD_CLIENT ||
         port->iokit_object == IO_HID_EVENT_CONSUMER_CLIENT) &&
        request.output_size > 0)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_UNSUPPORTED, NULL, 0);
    if (request.output_scalars > 16 || request.output_size > 4096)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    uint8_t body[4352] = {0};
    size_t offset = 0;
    uint32_t out_size = request.output_size;
    memcpy(body + offset, &out_size, 4);
    offset += 4;
    offset += (out_size + 3u) & ~3u;
    uint32_t out_scalars = request.output_scalars;
    memcpy(body + offset, &out_scalars, 4);
    offset += 4;
    offset += (size_t)out_scalars * sizeof(uint64_t);
    offset += 8; // ool_size[2] = 0
    return darwin_iokit_reply(memory, address, capacity, header, 0, body, offset);
}

typedef struct {
    KernelTask *task;
    const DarwinHost *darwin;
} DarwinGpuResolveCtx;

static void *darwin_gpu_resolve_guest(void *resolve_ctx, uint64_t guest_addr, size_t size) {
    const DarwinGpuResolveCtx *rctx = (const DarwinGpuResolveCtx *)resolve_ctx;
    const GuestMemory *memory = rctx && rctx->task ? rctx->task->process->memory : NULL;
    if (!memory || !guest_addr || !size) return NULL;
    // Verify the guest range is readable in the guest address space before exposing the host pointer.
    uint8_t first = 0, last = 0;
    if (guest_copy_in(memory, guest_addr, &first, 1) ||
        guest_copy_in(memory, guest_addr + size - 1, &last, 1))
        return NULL;
    return guest_memory_data(memory, guest_addr);
}

static int darwin_gpu_resolve_surface_fd(void *resolve_ctx, const VmiaGpuTextureDesc *desc,
                                         int *out_fd, uint64_t *out_offset, uint64_t *out_total_size) {
    const DarwinGpuResolveCtx *rctx = (const DarwinGpuResolveCtx *)resolve_ctx;
    if (!rctx || !rctx->task) return -1;
    KernelTask *task = rctx->task;
    uint64_t addr = desc->guest_pixels_addr;
    if (!kernel_darwin_surface_backing_fd(task, addr, out_fd, out_offset, out_total_size)) return 0;

    // Simulator local IOSurfaces have no IOSurfaceRoot record. Accept only a
    // whole writable Mach memory entry mapped at this exact pixel address.
    const GuestMemory *memory = task->process->memory;
    Instance *instance = task->process->instance;
    size_t index;
    if (!desc->has_surface || !desc->bytes_per_row || !desc->pixels_size ||
        desc->height > desc->pixels_size / desc->bytes_per_row ||
        !instance || !instance->objects || !instance->fetch_handle || !mm_find_region(memory, addr, &index))
        return -1;
    const GuestRegion *region = guest_region_at(memory, index);
    const unsigned required = GUEST_READ | GUEST_WRITE | GUEST_SHARED;
    KernelObjectKey key;
    int64_t handle = -1;
    if (region->start.value != addr || region->offset || region->size != desc->pixels_size ||
        (region->permissions & required) != required ||
        kernel_object_key(instance->objects, region->object, &key) ||
        key.kind != KERNEL_OBJECT_DARWIN_MEMORY || key.key[1] != desc->pixels_size ||
        instance->fetch_handle(instance, (int64_t)key.key[0], 0, &handle))
        return -1;
    *out_fd = (int)handle;
    *out_offset = 0;
    *out_total_size = desc->pixels_size;
    return 0;
}

static uint64_t darwin_gpu_map_shared_fd(void *resolve_ctx, int fd, uint64_t size) {
    const DarwinGpuResolveCtx *rctx = (const DarwinGpuResolveCtx *)resolve_ctx;
    if (!rctx || !rctx->darwin || !rctx->darwin->map_shared_object || fd < 0 || !size) return 0;
    const MmSource source = {.host_file = (int64_t)fd, .writable = 1};
    int64_t addr = rctx->darwin->map_shared_object(&source, 0, size, DARWIN_PROT_DEFAULT);
    return addr > 0 ? (uint64_t)addr : 0;
}

static void darwin_gpu_close_fd(void *resolve_ctx, int fd) {
    (void)resolve_ctx;
    if (fd >= 0) host_memory_close((int64_t)fd);
}

static uint64_t darwin_gpu_now_ns(void *resolve_ctx) {
    (void)resolve_ctx;
    return (uint64_t)kernel_clock_monotonic_ns();
}

static int darwin_gpu_client_rpc(KernelTask *task, const DarwinHost *darwin, DarwinPort *port, uint64_t address, uint32_t capacity,
                                 DarwinMachHeader header, uint32_t id, const uint8_t *args, size_t arg_size) {
    const GuestMemory *memory = task->process->memory;
    if (id == DARWIN_IO_SERVICE_CLOSE && !arg_size) {
        port->iokit_object = IO_CLOSED_CLIENT;
        return darwin_iokit_reply(memory, address, capacity, header, 0, NULL, 0);
    }
    if (id != DARWIN_IO_CONNECT_METHOD)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    DarwinIOMethod request;
    uint64_t output_address, output_capacity;
    if (!darwin_iokit_method_output(args, arg_size, &request, &output_address, &output_capacity) ||
        request.output_size > 1024 ||
        (output_capacity && (request.selector != VMIA_GPU_OP_GET_LIBRARY_FUNCTIONS ||
                             output_capacity > 65536 || output_address > UINT64_MAX - output_capacity)))
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    uint64_t in_scalars[16] = {0};
    for (uint32_t i = 0; i < request.scalar_count && i < 16; ++i)
        memcpy(&in_scalars[i], request.scalars + i * 8, 8);
    uint64_t out_scalars[16] = {0};
    uint32_t out_scalar_count = request.output_scalars;
    uint8_t out_struct[1024] = {0};
    // Function names can exceed the inline MIG reply. Stage them outside
    // guest memory and copy only the bytes actually returned by Metal.
    size_t out_struct_size = output_capacity ? (size_t)output_capacity : request.output_size;
    uint8_t *output = output_capacity ? malloc(out_struct_size) : out_struct;
    if (!output)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_NO_MEMORY, NULL, 0);
    DarwinGpuResolveCtx rctx = {.task = task, .darwin = darwin};
    KernelGpuResolveOps rops = {
        .ctx = &rctx,
        .resolve_guest = darwin_gpu_resolve_guest,
        .resolve_surface_fd = darwin_gpu_resolve_surface_fd,
        .map_shared_fd = darwin_gpu_map_shared_fd,
        .close_fd = darwin_gpu_close_fd,
        .now_ns = darwin_gpu_now_ns,
    };
    int err = kernel_gpu_dispatch(&task->process->darwin.gpu, request.selector,
                                  &rops,
                                  in_scalars, request.scalar_count,
                                  request.input, request.input_size,
                                  out_scalars, &out_scalar_count,
                                  output, &out_struct_size);
    uint64_t written = 0;
    if (output_capacity) {
        if (!err && (out_struct_size > output_capacity ||
                     (out_struct_size && guest_copy_out(memory, output_address, output, out_struct_size)))) {
            free(output);
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
        }
        free(output);
        written = out_struct_size;
        out_struct_size = 0;
    }
    if (err)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_UNSUPPORTED, NULL, 0);
    uint8_t body[1280] = {0};
    uint32_t out_sz = (uint32_t)out_struct_size;
    memcpy(body, &out_sz, 4);
    if (out_sz) memcpy(body + 4, out_struct, out_sz);
    size_t offset = 4 + ((out_sz + 3u) & ~3u);
    memcpy(body + offset, &out_scalar_count, 4);
    offset += 4;
    if (out_scalar_count) memcpy(body + offset, out_scalars, (size_t)out_scalar_count * sizeof(uint64_t));
    offset += (size_t)out_scalar_count * sizeof(uint64_t);
    memcpy(body + offset, &written, sizeof(written));
    offset += sizeof(written);
    return darwin_iokit_reply(memory, address, capacity, header, 0, body, offset);
}

// The virtual container has one unencrypted volume (index 0). macOS
// 26 first asks for the size of its list of unlock records. There is no
// backing key store or host device, so this read always reports zero.
static int darwin_apfs_client_rpc(KernelTask *task, DarwinPort *port, uint64_t address, uint32_t capacity,
                                  DarwinMachHeader header, uint32_t id, const uint8_t *args, size_t size) {
    const GuestMemory *memory = task->process->memory;
    if (id == DARWIN_IO_SERVICE_CLOSE && !size) {
        int result = darwin_iokit_reply(memory, address, capacity, header, 0, NULL, 0);
        if (!result) port->iokit_object = IO_CLOSED_CLIENT;
        return result;
    }
    if (id != DARWIN_IO_CONNECT_METHOD)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_UNSUPPORTED, NULL, 0);
    enum { LIST_UNLOCK_RECORDS_SIZE = 55 };
    DarwinIOMethod method;
    if (!darwin_iokit_method(args, size, &method))
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    if (method.selector != LIST_UNLOCK_RECORDS_SIZE)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_UNSUPPORTED, NULL, 0);
    uint32_t index;
    if (method.scalar_count || method.output_scalars || method.input_size != sizeof(index) ||
        method.output_size < sizeof(uint64_t))
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    memcpy(&index, method.input, sizeof(index));
    if (index) return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_NOT_FOUND, NULL, 0);
    const uint32_t reply[6] = {sizeof(uint64_t)}; // 8 inline bytes, no scalars or out-of-line output.
    return darwin_iokit_reply(memory, address, capacity, header, 0, reply, sizeof(reply));
}

static int darwin_vp_client_rpc(KernelTask *task, DarwinPort *port, uint64_t address, uint32_t capacity,
                                DarwinMachHeader header, uint32_t id, const uint8_t *args, size_t size) {
    const GuestMemory *memory = task->process->memory;
    if (id == DARWIN_IO_SERVICE_CLOSE && !size) {
        int result = darwin_iokit_reply(memory, address, capacity, header, 0, NULL, 0);
        if (!result) port->iokit_object = IO_CLOSED_CLIENT;
        return result;
    }
    if (id != DARWIN_IO_CONNECT_METHOD)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_UNSUPPORTED, NULL, 0);
    DarwinIOMethod method;
    if (!darwin_iokit_method(args, size, &method))
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    unsigned class_index = port->iokit_object == IO_APPLE_CREDENTIAL_MANAGER_CLIENT;
    uint32_t sequence = ++task->process->darwin.vp_call_counts[class_index];
    DarwinVPCall *call = &task->process->darwin.vp_calls[class_index][(sequence - 1) % DARWIN_VP_CALLS];
    call->count = sequence;
    call->selector = method.selector;
    call->scalar_count = method.scalar_count;
    call->input_size = method.input_size;
    call->output_scalars = method.output_scalars;
    call->output_size = method.output_size;
    call->command = port->iokit_object == IO_APPLE_CREDENTIAL_MANAGER_CLIENT && method.input_size >= 8 ?
                    method.input[4] : 0;
    call->first_scalar = 0;
    if (port->iokit_object == IO_APPLE_KEYSTORE_CLIENT && method.scalar_count)
        memcpy(&call->first_scalar, method.scalars, sizeof(call->first_scalar));
    call->status = DARWIN_IO_RETURN_UNSUPPORTED;
    if (port->iokit_object == IO_APPLE_KEYSTORE_CLIENT && method.selector == 0 &&
        !method.scalar_count && !method.input_size && !method.output_scalars && !method.output_size) {
        const uint32_t empty[4] = {0};
        call->status = 0;
        return darwin_iokit_reply(memory, address, capacity, header, 0, empty, sizeof(empty));
    }
    if (port->iokit_object == IO_APPLE_KEYSTORE_CLIENT && method.selector == 7 &&
        method.scalar_count == 1 && !method.input_size && method.output_scalars == 1 && !method.output_size) {
        int32_t handle = (int32_t)call->first_scalar;
        if (handle != -6 && handle != -3 && handle != 0) {
            call->status = handle < -3 ? DARWIN_IO_RETURN_NOT_FOUND : DARWIN_IO_RETURN_UNSUPPORTED;
            return darwin_iokit_reply(memory, address, capacity, header, call->status, NULL, 0);
        }
        const struct { uint32_t bytes, scalars; uint64_t state, ool_bytes; } reply = {0, 1, 4, 0};
        call->status = 0;
        return darwin_iokit_reply(memory, address, capacity, header, 0, &reply, sizeof(reply));
    }
    if (port->iokit_object == IO_APPLE_KEYSTORE_CLIENT && (method.selector == 17 || method.selector == 35) &&
        method.scalar_count <= 1 && !method.input_size && !method.output_scalars && method.output_size >= 117) {
        int32_t handle = method.scalar_count ? (int32_t)call->first_scalar : -3;
        if (handle != -6 && handle != -3 && handle != 0) {
            call->status = DARWIN_IO_RETURN_NOT_FOUND;
            return darwin_iokit_reply(memory, address, capacity, header, call->status, NULL, 0);
        }
        // ASN.1 DER SET returned by AppleKeyStore::get_device_state (lock_state=4 unlocked since boot).
        uint8_t der[117] = {
            0x31, 0x73,
            0x30, 0x07, 0x0c, 0x02, 'b', 'h',           0x02, 0x01, (uint8_t)(int8_t)handle,
            0x30, 0x08, 0x0c, 0x03, 'm', 'u', 'a',      0x02, 0x01, 0x0a,
            0x30, 0x07, 0x0c, 0x02, 's', 'b',           0x02, 0x01, 0x00,
            0x30, 0x08, 0x0c, 0x03, 's', 'f', 'a',      0x02, 0x01, 0x00,
            0x30, 0x08, 0x0c, 0x03, 's', 'g', 's',      0x02, 0x01, 0x00,
            0x30, 0x08, 0x0c, 0x03, 's', 'l', 's',      0x02, 0x01, 0x00,
            0x30, 0x08, 0x0c, 0x03, 's', 'm', 's',      0x02, 0x01, 0x00,
            0x30, 0x09, 0x0c, 0x04, 's', 'r', 'c', 'd', 0x02, 0x01, 0x00,
            0x30, 0x07, 0x0c, 0x02, 's', 's',           0x02, 0x01, 0x04,
            0x30, 0x19, 0x0c, 0x05, 'u', 'u', 'u', 'i', 'd',
            0x04, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        };
        uint8_t reply[4 + 120 + 4 + 8] = {0};
        uint32_t out_sz = sizeof(der);
        memcpy(reply, &out_sz, sizeof(out_sz));
        memcpy(reply + 4, der, sizeof(der));
        call->status = 0;
        return darwin_iokit_reply(memory, address, capacity, header, 0, reply, sizeof(reply));
    }
    if (port->iokit_object == IO_APPLE_KEYSTORE_CLIENT && method.selector == 30 &&
        method.scalar_count == 3 && !method.input_size && !method.output_scalars && !method.output_size) {
        uint64_t s[3] = {0};
        memcpy(s, method.scalars, sizeof(s));
        int32_t handle = (int32_t)s[0];
        if ((handle != -3 && handle != 0) || !s[1] || !s[2]) {
            call->status = DARWIN_IO_RETURN_BAD_ARGUMENT;
            return darwin_iokit_reply(memory, address, capacity, header, call->status, NULL, 0);
        }
        const uint32_t empty[4] = {0};
        call->status = 0;
        return darwin_iokit_reply(memory, address, capacity, header, 0, empty, sizeof(empty));
    }
    if (port->iokit_object == IO_APPLE_CREDENTIAL_MANAGER_CLIENT && method.selector == 0 &&
        !method.scalar_count && method.input_size == 9 && !method.output_scalars && method.output_size >= 1 &&
        !memcmp(method.input, "DRCS", 4) && method.input[4] == 0x16) {
        const uint32_t reply[5] = {1}; // One zero feature byte, no scalar or out-of-line output.
        call->status = 0;
        return darwin_iokit_reply(memory, address, capacity, header, 0, reply, sizeof(reply));
    }
    return darwin_iokit_reply(memory, address, capacity, header, call->status, NULL, 0);
}

// LiveFS selects a domain before registering the daemon's receive port.
// Only the default domain exists in the guest. The virtual root is already
// mounted, so there are no filesystem requests to enqueue on this endpoint.
static int darwin_lifs_client_rpc(KernelTask *task, DarwinPort *port, uint64_t address, uint32_t capacity,
                                  DarwinMachHeader header, uint32_t id, const uint8_t *bytes, size_t size) {
    const GuestMemory *memory = task->process->memory;
    enum { SELECT_DOMAIN = 1, DOMAIN_SIZE = 40, PREFIX = sizeof(DarwinMachHeader) + 8 };
    uint32_t status = DARWIN_IO_RETURN_BAD_ARGUMENT;
    if (id == DARWIN_IO_SERVICE_CLOSE && size == sizeof(DarwinMachHeader)) {
        int result = darwin_iokit_reply(memory, address, capacity, header, 0, NULL, 0);
        if (!result) {
            port->lifs.configured = port->lifs.notification = 0;
            port->iokit_object = IO_CLOSED_CLIENT;
        }
        return result;
    }
    if (id == DARWIN_IO_CONNECT_METHOD) {
        DarwinIOMethod method;
        if (size >= PREFIX && !memcmp(bytes + sizeof(DarwinMachHeader), darwin_iokit_ndr, 8) &&
            darwin_iokit_method(bytes + PREFIX, size - PREFIX, &method)) {
            if (method.selector != SELECT_DOMAIN) status = DARWIN_IO_RETURN_UNSUPPORTED;
            else if (!method.scalar_count && !method.output_size && !method.output_scalars &&
                     method.input_size == DOMAIN_SIZE) {
                if (method.input[0]) status = DARWIN_IO_RETURN_UNSUPPORTED;
                else {
                    const uint32_t empty[4] = {0}; // No inline, scalar or out-of-line output.
                    int result = darwin_iokit_reply(memory, address, capacity, header, 0, empty, sizeof(empty));
                    if (!result) port->lifs.configured = 1;
                    return result;
                }
            }
        }
    } else if (id == DARWIN_IO_CONNECT_SET_NOTIFICATION_PORT) {
        struct {
            DarwinMachHeader header;
            uint32_t descriptors;
            DarwinMachPortDescriptor target;
            uint8_t ndr[8];
            uint32_t type, reference[2];
        } request;
        _Static_assert(sizeof(request) == 60, "IOConnectSetNotificationPort request");
        if (size == sizeof(request)) {
            memcpy(&request, bytes, size);
            DarwinPort *target = darwin_port(&task->process->darwin, request.target.name);
            if (!port->lifs.configured) status = DARWIN_IO_RETURN_NOT_OPEN;
            else if ((request.header.bits & 0x80000000u) && request.descriptors == 1 &&
                     !request.target.type && request.target.disposition == MACH_MAKE_SEND &&
                     !memcmp(request.ndr, darwin_iokit_ndr, sizeof(request.ndr)) &&
                     !request.type && !request.reference[0] && !request.reference[1] &&
                     target && target->kind == DARWIN_PORT_RECEIVE) {
                int result = darwin_iokit_reply(memory, address, capacity, header, 0, NULL, 0);
                if (!result) port->lifs.notification = request.target.name;
                return result;
            }
        }
    } else status = DARWIN_IO_RETURN_UNSUPPORTED;
    return darwin_iokit_reply(memory, address, capacity, header, status, NULL, 0);
}

static int darwin_iokit_rpc(KernelTask *task, const DarwinHost *darwin, DarwinPort *port,
                            uint64_t address, uint32_t local,
                           uint32_t id, uint32_t sent, uint32_t capacity) {
    const GuestMemory *memory = task->process->memory;
    enum { HEADER = sizeof(DarwinMachHeader), NDR = 8,
           MAX_REQUEST = 64 + DARWIN_IO_NAME_MAX + DARWIN_IO_INBAND_MAX + 8 * sizeof(uint64_t) };
    uint8_t request[MAX_REQUEST];
    if (sent < HEADER || sent > sizeof(request)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, address, request, sent)) return DARWIN_KERN_INVALID_ADDRESS;
    DarwinMachHeader header = {.bits = 18u << 8, .local_port = local, .id = (int32_t)id + 100};
    unsigned object = port ? port->iokit_object : IO_MAIN;
    if (!port) {
        if (sent != HEADER) return DARWIN_KERN_INVALID_ARGUMENT;
        return darwin_iokit_port_reply(task, darwin, address, capacity, header, IO_MAIN, 0);
    }
    if (object == IO_LIFS_CLIENT)
        return darwin_lifs_client_rpc(task, port, address, capacity, header, id, request, sent);
    if (id == DARWIN_IO_SERVICE_OPEN_EXTENDED)
        return darwin_iokit_open(task, darwin, address, sent, capacity, header, object, request);
    if (id == DARWIN_IO_ADD_MATCH_NOTIFICATION_BIN && object == IO_MAIN)
        return darwin_iokit_matching_notification(task, address, capacity, header, request, sent);
    if (id == DARWIN_IO_ADD_INTEREST_NOTIFICATION_64 && object >= IO_REGISTRY_ROOT && object < IO_REGISTRY_END)
        return darwin_iokit_interest_notification(task, address, capacity, header, request, sent);
    if (id == DARWIN_IO_CONNECT_ASYNC_METHOD &&
        (object == IO_SURFACE_CLIENT || object == IO_FRAMEBUFFER_CLIENT || object == IO_HID_CLIENT ||
         object == IO_HID_OPEN_CLIENT || object == IO_HID_KBD_CLIENT || object == IO_HID_KBD_OPEN_CLIENT ||
         object == IO_HID_EVENT_POINTER_CLIENT || object == IO_HID_EVENT_KBD_CLIENT ||
         object == IO_HID_EVENT_CONSUMER_CLIENT ||
         object == IO_HID_SYSTEM_CLIENT || object == IO_PM_ROOT_DOMAIN_CLIENT ||
         object == IO_VIRTIO_SOUND_CLIENT)) {
        enum { ASYNC_PREFIX = HEADER + 16 }; // msgh_body(4) + wake_port descriptor(12)
        if (sent < ASYNC_PREFIX + NDR + 4 || memcmp(request + ASYNC_PREFIX, darwin_iokit_ndr, NDR))
            return DARWIN_KERN_INVALID_ARGUMENT;
        uint32_t ref_count = 0;
        memcpy(&ref_count, request + ASYNC_PREFIX + NDR, 4);
        if (ref_count > 8 || sent < ASYNC_PREFIX + NDR + 4 + (size_t)ref_count * 8)
            return DARWIN_KERN_INVALID_ARGUMENT;
        size_t moff = ASYNC_PREFIX + NDR + 4 + (size_t)ref_count * 8;
        DarwinIOMethod mreq;
        if (!darwin_iokit_method(request + moff, sent - moff, &mreq) ||
            mreq.output_scalars > 16 || mreq.output_size > 1024)
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
        if (object == IO_SURFACE_CLIENT && mreq.selector == 40) {
            // IOSurfaceSharedEventAddEventListener: register (listener_obj = refs[2], wake_port, refs[0..7]).
            DarwinMachPortDescriptor wake_desc;
            memcpy(&wake_desc, request + HEADER + 4, sizeof(wake_desc));
            uint64_t refs[8] = {0};
            if (ref_count) memcpy(refs, request + ASYNC_PREFIX + NDR + 4, (size_t)ref_count * sizeof(uint64_t));
            uint64_t listener_obj = refs[2]; // kIOAsyncCalloutRefconIndex
            DarwinAbiState *state = &task->process->darwin;
            size_t slot = DARWIN_SHARED_EVENT_LISTENERS_MAX;
            for (size_t i = 0; i < DARWIN_SHARED_EVENT_LISTENERS_MAX; ++i) {
                if (state->shared_event_listeners[i].active &&
                    state->shared_event_listeners[i].listener_obj == listener_obj) {
                    slot = i;
                    break;
                }
                if (slot == DARWIN_SHARED_EVENT_LISTENERS_MAX && !state->shared_event_listeners[i].active)
                    slot = i;
            }
            if (slot == DARWIN_SHARED_EVENT_LISTENERS_MAX)
                return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_NO_MEMORY, NULL, 0);
            state->shared_event_listeners[slot] = (DarwinSharedEventListener){
                .active = 1,
                .wake_port = wake_desc.name,
                .listener_obj = listener_obj,
            };
            memcpy(state->shared_event_listeners[slot].refs, refs, sizeof(refs));
            uint8_t out_body[16] = {0};
            return darwin_iokit_reply(memory, address, capacity, header, 0, out_body, sizeof(out_body));
        }
        if (object == IO_VIRTIO_SOUND_CLIENT) {
            KernelDarwinDevices *dev = task->process->instance ? task->process->instance->darwin_devices : NULL;
            const HostAudio *audio = task->process->instance ? kernel_audio_host(task->process->instance->audio) : NULL;
            uint8_t out_struct[1024] = {0};
            size_t out_struct_size = 0;
            uint64_t out_scalars[16] = {0};
            uint32_t out_scalar_count = 0;
            uint32_t st = darwin_device_virtio_sound_call_method(dev, audio, &mreq, out_struct, sizeof(out_struct),
                                                                 &out_struct_size, out_scalars, &out_scalar_count);
            if (st) return darwin_iokit_reply(memory, address, capacity, header, st, NULL, 0);
            DarwinMachPortDescriptor wake_desc;
            memcpy(&wake_desc, request + HEADER + 4, sizeof(wake_desc));
            uint64_t refs[8] = {0};
            if (ref_count) memcpy(refs, request + ASYNC_PREFIX + NDR + 4, (size_t)ref_count * sizeof(uint64_t));
            darwin_iokit_send_async_complete(task, darwin, wake_desc.name, refs, st, NULL, 0);
            uint8_t out_body[1280] = {0};
            uint32_t out_sz = (uint32_t)out_struct_size;
            memcpy(out_body, &out_sz, 4);
            if (out_sz) memcpy(out_body + 4, out_struct, out_sz);
            size_t off = 4 + ((out_sz + 3u) & ~3u);
            memcpy(out_body + off, &out_scalar_count, 4);
            off += 4;
            if (out_scalar_count) {
                memcpy(out_body + off, out_scalars, (size_t)out_scalar_count * sizeof(uint64_t));
                off += (size_t)out_scalar_count * sizeof(uint64_t);
            }
            off += 8;
            return darwin_iokit_reply(memory, address, capacity, header, 0, out_body, off);
        }
        uint8_t out_body[1280] = {0};
        uint32_t out_sz = mreq.output_size, out_sc = mreq.output_scalars;
        memcpy(out_body, &out_sz, 4);
        size_t off = 4 + ((out_sz + 3u) & ~3u);
        memcpy(out_body + off, &out_sc, 4);
        off += 4 + (size_t)out_sc * sizeof(uint64_t) + 8;
        return darwin_iokit_reply(memory, address, capacity, header, 0, out_body, off);
    }
    if (id == DARWIN_IO_CONNECT_SET_NOTIFICATION_PORT &&
        (object == IO_FRAMEBUFFER_CLIENT || object == IO_HID_SYSTEM_CLIENT ||
         object == IO_HID_CLIENT || object == IO_HID_OPEN_CLIENT ||
         object == IO_HID_KBD_CLIENT || object == IO_HID_KBD_OPEN_CLIENT ||
         object == IO_HID_EVENT_POINTER_CLIENT || object == IO_HID_EVENT_KBD_CLIENT ||
         object == IO_HID_EVENT_CONSUMER_CLIENT ||
         object == IO_SURFACE_CLIENT ||
         object == IO_PM_ROOT_DOMAIN_CLIENT || object == IO_SMC_CLIENT ||
         object == IO_BACKLIGHT_CLIENT || object == IO_VIRTIO_SOUND_CLIENT ||
         object == IO_WATCHDOG_CLIENT || object == IO_BOOT_POLICY_CLIENT ||
         object == IO_ENDPOINT_SECURITY_CLIENT)) {
        if ((object == IO_HID_EVENT_POINTER_CLIENT || object == IO_HID_EVENT_KBD_CLIENT ||
             object == IO_HID_EVENT_CONSUMER_CLIENT) && sent >= 40) {
            DarwinMachPortDescriptor wake;
            memcpy(&wake, request + HEADER + 4, sizeof(wake));
            int idx = object == IO_HID_EVENT_CONSUMER_CLIENT ? 2 : (object == IO_HID_EVENT_KBD_CLIENT ? 1 : 0);
            task->process->darwin.hid_queues[idx].wake_port = wake.name;
        }
        return darwin_iokit_reply(memory, address, capacity, header, 0, NULL, 0);
    }
    if (id == DARWIN_IO_CONNECT_MAP_MEMORY_INTO_TASK &&
        (object == IO_HID_EVENT_POINTER_CLIENT || object == IO_HID_EVENT_KBD_CLIENT ||
         object == IO_HID_EVENT_CONSUMER_CLIENT)) {
        int idx = object == IO_HID_EVENT_CONSUMER_CLIENT ? 2 : (object == IO_HID_EVENT_KBD_CLIENT ? 1 : 0);
        DarwinAbiState *st = &task->process->darwin;
        if (!st->hid_queues[idx].queue_addr) {
            GuestSyscall map_call = {.number = 222, .args = {0, 16384, 3, 0x22, (uint64_t)-1, 0}};
            int64_t mapped = kernel_darwin_linux_syscall(task, &map_call).value;
            if (mapped < 0) return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_NO_MEMORY, NULL, 0);
            uint32_t hdr[3] = {16320, 0, 0};
            if (guest_copy_out(memory, (uint64_t)mapped, hdr, sizeof(hdr)))
                return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_VM_ERROR, NULL, 0);
            st->hid_queues[idx].queue_addr = (uint64_t)mapped;
            st->hid_queues[idx].queue_size = 16320;
            st->mach_poll_dirty = 1;
        }
        struct { uint64_t addr, size; } out = {st->hid_queues[idx].queue_addr, 16384};
        return darwin_iokit_reply(memory, address, capacity, header, 0, &out, sizeof(out));
    }
    if (id == DARWIN_IO_CONNECT_UNMAP_MEMORY_FROM_TASK &&
        (object == IO_HID_EVENT_POINTER_CLIENT || object == IO_HID_EVENT_KBD_CLIENT ||
         object == IO_HID_EVENT_CONSUMER_CLIENT))
        return darwin_iokit_reply(memory, address, capacity, header, 0, NULL, 0);
    const uint8_t *args = request + HEADER + NDR;
    size_t arg_size = sent >= HEADER + NDR ? sent - HEADER - NDR : 0;
    if (sent != HEADER && (sent < HEADER + NDR || memcmp(request + HEADER, darwin_iokit_ndr, NDR)))
        return DARWIN_KERN_INVALID_ARGUMENT;
    if (object == IO_APFS_CLIENT)
        return darwin_apfs_client_rpc(task, port, address, capacity, header, id, args, arg_size);
    if (object == IO_APPLE_KEYSTORE_CLIENT || object == IO_APPLE_CREDENTIAL_MANAGER_CLIENT)
        return darwin_vp_client_rpc(task, port, address, capacity, header, id, args, arg_size);
    if (object == IO_SURFACE_CLIENT || object == IO_CLOSED_CLIENT)
        return darwin_surface_client_rpc(task, darwin, port, address, capacity, header, id, args, arg_size);
    if (object == IO_FRAMEBUFFER_CLIENT)
        return darwin_framebuffer_client_rpc(task, darwin, port, address, capacity, header, id, args, arg_size);
    if (object == IO_HID_CLIENT || object == IO_HID_OPEN_CLIENT ||
        object == IO_HID_KBD_CLIENT || object == IO_HID_KBD_OPEN_CLIENT)
        return darwin_hid_client_rpc(task, port, address, capacity, header, id, args, arg_size);
    if (object == IO_HID_SYSTEM_CLIENT || object == IO_PM_ROOT_DOMAIN_CLIENT ||
        object == IO_HID_EVENT_POINTER_CLIENT || object == IO_HID_EVENT_KBD_CLIENT ||
        object == IO_HID_EVENT_CONSUMER_CLIENT)
        return darwin_hid_system_client_rpc(task, port, address, capacity, header, id, args, arg_size);
    if (object == IO_ACCELERATOR_CLIENT)
        return darwin_gpu_client_rpc(task, darwin, port, address, capacity, header, id, args, arg_size);
    if (object == IO_SMC_CLIENT)
        return darwin_smc_client_rpc(task, port, address, capacity, header, id, args, arg_size);
    if (object == IO_BACKLIGHT_CLIENT)
        return darwin_backlight_client_rpc(task, port, address, capacity, header, id, args, arg_size);
    if (object == IO_VIRTIO_SOUND_CLIENT)
        return darwin_virtio_sound_client_rpc(task, port, address, capacity, header, id, args, arg_size);
    if (object == IO_WATCHDOG_CLIENT)
        return darwin_watchdog_client_rpc(task, port, address, capacity, header, id, args, arg_size);
    if (object == IO_BOOT_POLICY_CLIENT)
        return darwin_boot_policy_client_rpc(task, port, address, capacity, header, id, args, arg_size);
    if (object == IO_ENDPOINT_SECURITY_CLIENT)
        return darwin_endpoint_security_client_rpc(task, port, address, capacity, header, id, args, arg_size);
    uint32_t status = DARWIN_IO_RETURN_BAD_ARGUMENT;
    if (id == DARWIN_IO_ENTRY_CREATE_ITERATOR && object >= IO_REGISTRY_ROOT && object < IO_REGISTRY_END) {
        const char *plane = darwin_iokit_read_string(&args, &arg_size, DARWIN_IO_NAME_MAX);
        int index = plane ? darwin_iokit_plane(plane) : -1;
        if (index >= 0 && arg_size == sizeof(uint32_t)) {
            uint32_t flags;
            memcpy(&flags, args, sizeof(flags));
            if (!(flags & ~(IO_WALK_RECURSIVE | IO_WALK_PARENTS))) {
                uint32_t walk = object | ((uint32_t)index << 8) | (flags << 16);
                return darwin_iokit_port_reply(task, darwin, address, capacity, header, IO_REGISTRY_ITERATOR, walk);
            }
        }
    } else if (object == IO_MAIN) {
        if (id == DARWIN_IO_OBJECT_GET_SUPERCLASS) {
            const char *class = darwin_iokit_string(args, arg_size, DARWIN_IO_NAME_MAX);
            const char *super = darwin_iokit_superclass(class);
            if (super) return darwin_iokit_string_reply(memory, address, capacity, header, super);
            status = class ? DARWIN_IO_RETURN_NOT_FOUND : DARWIN_IO_RETURN_BAD_ARGUMENT;
        }
        if (id == DARWIN_IO_GET_ROOT_ENTRY && sent == HEADER)
            return darwin_iokit_port_reply(task, darwin, address, capacity, header, IO_REGISTRY_ROOT, 0);
        if (id == DARWIN_IO_SERVER_VERSION && sent == HEADER) {
            const uint32_t version[] = {20140421, 0}; // First revision with in-band binary matching.
            return darwin_iokit_reply(memory, address, capacity, header, 0, version, sizeof(version));
        }
        if (id == DARWIN_IO_ENTRY_FROM_PATH) {
            const char *path = darwin_iokit_string(args, arg_size, DARWIN_IO_PATH_MAX);
            if (path) {
                for (unsigned entry = IO_PLATFORM; entry < IO_REGISTRY_END; ++entry)
                    for (unsigned plane = 0; plane < IO_PLANE_COUNT; ++plane) {
                        const char *entry_path = darwin_io_registry[entry].planes[plane].path;
                        if (entry_path && !strcmp(path, entry_path))
                            return darwin_iokit_port_reply(task, darwin, address, capacity, header, entry, 0);
                    }
                status = DARWIN_IO_RETURN_NO_DEVICE;
            }
        }
        if ((id == DARWIN_IO_MATCH_SERVICE_BIN || id == DARWIN_IO_MATCH_SERVICES_BIN) && arg_size >= 4) {
            uint32_t count;
            memcpy(&count, args, 4);
            if (count <= DARWIN_IO_INBAND_MAX && ((count + 3) & ~3u) == arg_size - 4) {
                uint64_t matches;
                if (!darwin_iokit_matching_entries(task, args + 4, count, 0, &matches)) status = DARWIN_IO_RETURN_UNSUPPORTED;
                else {
                    if (id == DARWIN_IO_MATCH_SERVICE_BIN && matches)
                        return darwin_iokit_port_reply(task, darwin, address, capacity, header, darwin_iokit_first_entry(matches), 0);
                    if (id == DARWIN_IO_MATCH_SERVICES_BIN)
                        return darwin_iokit_port_reply(task, darwin, address, capacity, header, IO_ITERATOR, matches);
                    status = DARWIN_IO_RETURN_NO_DEVICE;
                }
            }
        }
    } else if ((object == IO_ITERATOR || object == IO_REGISTRY_ITERATOR) && sent == HEADER) {
        if (id == DARWIN_IO_ITERATOR_NEXT) {
            unsigned entry = 0;
            if (object == IO_REGISTRY_ITERATOR) {
                unsigned start = port->iokit_matches & 255, plane = (port->iokit_matches >> 8) & 255;
                if (start >= IO_REGISTRY_ROOT && start < IO_REGISTRY_END && plane < IO_PLANE_COUNT) {
                    uint64_t seen = IO_ENTRY_BIT(start);
                    entry = darwin_iokit_walk(start, plane, port->iokit_matches >> 16, port->iokit_remaining, &seen);
                }
            } else {
                entry = darwin_iokit_first_entry(port->iokit_remaining);
            }
            if (entry) {
                int result = darwin_iokit_port_reply(task, darwin, address, capacity, header, entry, 0);
                if (!result) port->iokit_remaining &= ~IO_ENTRY_BIT(entry);
                return result;
            }
            status = DARWIN_IO_RETURN_NO_DEVICE;
        } else if (id == DARWIN_IO_ITERATOR_RESET) {
            int result = darwin_iokit_reply(memory, address, capacity, header, 0, NULL, 0);
            if (!result) port->iokit_remaining = object == IO_REGISTRY_ITERATOR ? UINT64_MAX : port->iokit_matches;
            return result;
        } else if (id == DARWIN_IO_ITERATOR_IS_VALID) {
            const uint32_t valid = 1; // The VMIA registry currently has no mutable devices.
            return darwin_iokit_reply(memory, address, capacity, header, 0, &valid, sizeof(valid));
        }
    } else if (object >= IO_REGISTRY_ROOT && object < IO_REGISTRY_END) {
        const DarwinRegistryEntry *entry = &darwin_io_registry[object];
        if (id == DARWIN_IO_OBJECT_GET_CLASS && sent == HEADER)
            return darwin_iokit_string_reply(memory, address, capacity, header, entry->class);
        if (id == DARWIN_IO_ENTRY_GET_NAME && sent == HEADER)
            return darwin_iokit_string_reply(memory, address, capacity, header, entry->name);
        if (id == DARWIN_IO_ENTRY_GET_PATH || id == DARWIN_IO_ENTRY_GET_NAME_IN_PLANE ||
            id == DARWIN_IO_ENTRY_GET_CHILDREN || id == DARWIN_IO_ENTRY_GET_PARENTS) {
            const char *plane = darwin_iokit_string(args, arg_size, DARWIN_IO_NAME_MAX);
            int index = plane ? darwin_iokit_plane(plane) : -1;
            if (index >= 0) {
                const DarwinRegistryPlaneEntry *location = &entry->planes[index];
                if (id == DARWIN_IO_ENTRY_GET_CHILDREN || id == DARWIN_IO_ENTRY_GET_PARENTS) {
                    uint64_t links = id == DARWIN_IO_ENTRY_GET_CHILDREN ? location->children : location->parents;
                    return darwin_iokit_port_reply(task, darwin, address, capacity, header, IO_ITERATOR, links);
                }
                if (location->path) {
                    const char *value = id == DARWIN_IO_ENTRY_GET_PATH ? location->path : entry->name;
                    return darwin_iokit_string_reply(memory, address, capacity, header, value);
                }
            }
        }
        if (id == DARWIN_IO_ENTRY_GET_ID && sent == HEADER) {
            const uint32_t entry_id[] = {object, 1}; // Stable IDs for the lifetime of this registry.
            return darwin_iokit_reply(memory, address, capacity, header, 0, entry_id, sizeof(entry_id));
        }
        if (id == DARWIN_IO_SERVICE_GET_BUSY_STATE && sent == HEADER && entry->planes[IO_SERVICE_PLANE].path) {
            const uint32_t busy = 0;
            return darwin_iokit_reply(memory, address, capacity, header, 0, &busy, sizeof(busy));
        }
        if (id == DARWIN_IO_SERVICE_GET_STATE && sent == HEADER && entry->planes[IO_SERVICE_PLANE].path) {
            enum { REGISTERED = 2 };
            // The published service is active. No driver matching or asynchronous work has run.
            const uint32_t state[] = {REGISTERED, 0, 0, 0, 0};
            return darwin_iokit_reply(memory, address, capacity, header, 0, state, sizeof(state));
        }
        if (id == DARWIN_IO_OBJECT_CONFORMS_TO) {
            const char *class = darwin_iokit_string(args, arg_size, DARWIN_IO_NAME_MAX);
            if (class) {
                uint32_t matches = (uint32_t)darwin_iokit_conforms(object, class);
                return darwin_iokit_reply(memory, address, capacity, header, 0, &matches, sizeof(matches));
            }
        }
        if (id == DARWIN_IO_MATCH_PROPERTY_TABLE_BIN && arg_size >= 4) {
            uint32_t count;
            memcpy(&count, args, 4);
            if (count <= DARWIN_IO_INBAND_MAX && ((count + 3) & ~3u) == arg_size - 4) {
                uint64_t matches = 0;
                if (!darwin_iokit_matching_entries(task, args + 4, count, 1, &matches))
                    status = DARWIN_IO_RETURN_UNSUPPORTED;
                else {
                    uint32_t matched = (matches & IO_ENTRY_BIT(object)) ? 1u : 0u;
                    return darwin_iokit_reply(memory, address, capacity, header, 0, &matched, sizeof(matched));
                }
            }
        }
        if (id == DARWIN_IO_ENTRY_SET_PROPERTIES && (object == IO_NVRAM || object == IO_BACKLIGHT || object == IO_SMC)) {
            // Accept NVRAM property updates cleanly (mutable in-memory store).
            uint32_t result_code = 0;
            return darwin_iokit_reply(memory, address, capacity, header, 0, &result_code, sizeof(result_code));
        }
        if (id == DARWIN_IO_ENTRY_GET_PROPERTIES_BIN_BUF || id == DARWIN_IO_ENTRY_GET_PROPERTY_BIN_BUF)
            return darwin_iokit_property_rpc(task, address, capacity, header, object, args, arg_size,
                                             id == DARWIN_IO_ENTRY_GET_PROPERTIES_BIN_BUF);
        if (id == DARWIN_IO_ENTRY_GET_PROPERTY) status = DARWIN_IO_RETURN_UNSUPPORTED;
    }
    return darwin_iokit_reply(memory, address, capacity, header, status, NULL, 0);
}

static int darwin_vm_region_find(const GuestMemory *memory, uint64_t addr, uint64_t *out_start,
                                 uint64_t *out_size, unsigned *out_perms, uint64_t *out_offset) {
    int found = 0;
    uint64_t best_start = 0, best_size = 0, best_offset = 0;
    unsigned best_perms = 0;
    for (size_t i = 0; i < memory->region_count; ++i) {
        const GuestRegion *r = guest_region_at(memory, i);
        if (!r->size || (r->permissions & GUEST_PERMANENT)) continue;
        if (r->start.value + r->size <= addr) continue;
        // A Darwin mapping may have been appended after higher-address regions.
        if (found && r->start.value >= best_start) continue;
        best_start = r->start.value;
        best_size = r->size;
        best_perms = r->permissions;
        best_offset = r->offset;
        found = 1;
    }
    if (memory->stack.size && memory->stack.start.value + memory->stack.size > addr &&
        (!found || memory->stack.start.value < best_start)) {
        best_start = memory->stack.start.value;
        best_size = memory->stack.size;
        best_perms = GUEST_READ | GUEST_WRITE;
        best_offset = 0;
        found = 1;
    }
    if (!found) return 0;
    *out_start = best_start;
    *out_size = best_size;
    *out_perms = best_perms;
    *out_offset = best_offset;
    return 1;
}

static int64_t darwin_mach_unmap(KernelTask *task, uint64_t start, uint64_t size);

static int darwin_mach_vm_rpc(KernelTask *task, uint64_t send_address,
                              uint64_t receive_address, uint32_t local, uint32_t id, uint32_t sent,
                              uint32_t capacity) {
    const GuestMemory *memory = task->process->memory;
    uint8_t req[64];
    if (sent < 32 || sent > sizeof(req) || guest_copy_in(memory, send_address, req, sent))
        return MACH_SEND_INVALID_DATA;
    if (id == 4816) { // mach_vm_region
        if (sent != 48) return MACH_SEND_INVALID_DATA;
        uint64_t addr = 0;
        uint32_t flavor = 0, count = 0;
        memcpy(&addr, req + 32, 8);
        memcpy(&flavor, req + 40, 4);
        memcpy(&count, req + 44, 4);
        uint64_t rstart = 0, rsize = 0, roff = 0;
        unsigned rperms = 0;
        if (!darwin_vm_region_find(memory, addr, &rstart, &rsize, &rperms, &roff)) {
            if (capacity < sizeof(DarwinMachStatusReply)) return MACH_RECEIVE_TOO_LARGE;
            DarwinMachStatusReply err = {
                .header = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                           .local_port = local, .id = 4916},
                .ndr = {[4] = 1}, .result = DARWIN_KERN_INVALID_ADDRESS, .trailer_size = 8,
            };
            return guest_copy_out(memory, receive_address, &err, sizeof(err)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
        }
        uint32_t prot = (rperms & GUEST_READ ? 1u : 0u) | (rperms & GUEST_WRITE ? 2u : 0u) |
                        (rperms & GUEST_EXEC ? 4u : 0u);
        uint32_t max_prot = (rperms & GUEST_NO_ACCESS) ? 0u :
            (7u & ~(rperms & GUEST_SHARED_NO_WRITE ? 2u : 0u) & ~(rperms & GUEST_NO_EXEC ? 4u : 0u));
        uint32_t info[10] = {0};
        uint32_t out_cnt = 9;
        if (flavor == 13) { // VM_REGION_EXTENDED_INFO
            out_cnt = 8;
            info[0] = prot;
            info[4] = (rperms & GUEST_SHARED) ? 4u : 3u;
            info[6] = (uint32_t)(rsize / memory->page_size);
        } else { // VM_REGION_BASIC_INFO_64 (9)
            out_cnt = 9;
            info[0] = prot;
            info[1] = max_prot;
            info[2] = (rperms & GUEST_SHARED) ? 0u : 1u;
            info[3] = (rperms & GUEST_SHARED) ? 1u : 0u;
            memcpy(&info[5], &roff, 8);
        }
        if (out_cnt > count && count) out_cnt = count;
        if (out_cnt > 10) out_cnt = 10;
        #pragma pack(push, 4)
        struct {
            DarwinMachHeader header;
            uint32_t descriptors;
            DarwinMachPortDescriptor object_name;
            uint8_t ndr[8];
            uint64_t address, size;
            uint32_t info_count;
            uint32_t info[10];
            uint32_t trailer_type, trailer_size;
        } reply = {0};
        #pragma pack(pop)
        uint32_t msg_size = 0x44u + out_cnt * 4u;
        if (capacity < msg_size + 8u) return MACH_RECEIVE_TOO_LARGE;
        reply.header = (DarwinMachHeader){
            .bits = 0x80000000u | (MACH_MOVE_SEND_ONCE << 8), .size = msg_size,
            .local_port = local, .id = 4916,
        };
        reply.descriptors = 1;
        reply.object_name.disposition = MACH_MOVE_SEND;
        reply.ndr[4] = 1;
        reply.address = rstart;
        reply.size = rsize;
        reply.info_count = out_cnt;
        memcpy(reply.info, info, out_cnt * 4u);
        uint8_t out_buf[128] = {0};
        memcpy(out_buf, &reply, msg_size);
        uint32_t trailer[2] = {0, 8};
        memcpy(out_buf + msg_size, trailer, 8);
        return guest_copy_out(memory, receive_address, out_buf, msg_size + 8u) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    if (id == 4815) { // mach_vm_region_recurse
        if (sent != 48) return MACH_SEND_INVALID_DATA;
        uint64_t addr = 0;
        uint32_t depth = 0, count = 0;
        memcpy(&addr, req + 32, 8);
        memcpy(&depth, req + 40, 4);
        memcpy(&count, req + 44, 4);
        uint64_t rstart = 0, rsize = 0, roff = 0;
        unsigned rperms = 0;
        if (!darwin_vm_region_find(memory, addr, &rstart, &rsize, &rperms, &roff)) {
            if (capacity < sizeof(DarwinMachStatusReply)) return MACH_RECEIVE_TOO_LARGE;
            DarwinMachStatusReply err = {
                .header = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                           .local_port = local, .id = 4915},
                .ndr = {[4] = 1}, .result = DARWIN_KERN_INVALID_ADDRESS, .trailer_size = 8,
            };
            return guest_copy_out(memory, receive_address, &err, sizeof(err)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
        }
        uint32_t prot = (rperms & GUEST_READ ? 1u : 0u) | (rperms & GUEST_WRITE ? 2u : 0u) |
                        (rperms & GUEST_EXEC ? 4u : 0u);
        uint32_t max_prot = (rperms & GUEST_NO_ACCESS) ? 0u :
            (7u & ~(rperms & GUEST_SHARED_NO_WRITE ? 2u : 0u) & ~(rperms & GUEST_NO_EXEC ? 4u : 0u));
        uint32_t out_cnt = count >= 19 ? 19u : (count >= 12 ? 12u : count);
        uint32_t info[19] = {0};
        info[0] = prot;
        info[1] = max_prot;
        info[2] = (rperms & GUEST_SHARED) ? 0u : 1u;
        memcpy(&info[3], &roff, 8);
        info[6] = (uint32_t)(rsize / memory->page_size);
        info[10] = 1u;
        info[11] = ((rperms & GUEST_SHARED) ? 4u : 3u) << 24;
        uint32_t msg_size = 0x3cu + out_cnt * 4u;
        if (capacity < msg_size + 8u) return MACH_RECEIVE_TOO_LARGE;
        uint8_t out_buf[160] = {0};
        DarwinMachHeader hdr = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = msg_size, .local_port = local, .id = 4915};
        memcpy(out_buf, &hdr, 24);
        out_buf[28] = 1; // ndr[4]
        memcpy(out_buf + 0x24, &rstart, 8);
        memcpy(out_buf + 0x2c, &rsize, 8);
        memcpy(out_buf + 0x34, &depth, 4);
        memcpy(out_buf + 0x38, &out_cnt, 4);
        if (out_cnt) memcpy(out_buf + 0x3c, info, out_cnt * 4u);
        uint32_t trailer[2] = {0, 8};
        memcpy(out_buf + msg_size, trailer, 8);
        return guest_copy_out(memory, receive_address, out_buf, msg_size + 8u) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    if (id == 4801 && sent == 48) { // mach_vm_deallocate
        uint64_t addr = 0, sz = 0;
        memcpy(&addr, req + 32, 8);
        memcpy(&sz, req + 40, 8);
        uint32_t rc = darwin_mach_unmap(task, addr, sz) < 0 ? DARWIN_KERN_INVALID_ARGUMENT : 0;
        if (capacity < sizeof(DarwinMachStatusReply)) return MACH_RECEIVE_TOO_LARGE;
        DarwinMachStatusReply r = {.header = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                                              .local_port = local, .id = 4901}, .ndr = {[4] = 1}, .result = rc, .trailer_size = 8};
        return guest_copy_out(memory, receive_address, &r, sizeof(r)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    if (id == 4802 && sent == 56) { // mach_vm_protect
        uint64_t addr = 0, sz = 0;
        uint32_t set_max = 0, prot = 0;
        memcpy(&addr, req + 32, 8);
        memcpy(&sz, req + 40, 8);
        memcpy(&set_max, req + 48, 4);
        memcpy(&prot, req + 52, 4);
        uint32_t rc = 0;
        if (!set_max && sz) {
            GuestSyscall call = {.number = 226, .args = {addr, sz, prot & 7u}};
            int64_t r = kernel_darwin_linux_syscall(task, &call).value;
            if (r < 0) rc = r == -LINUX_EACCES ? DARWIN_KERN_PROTECTION_FAILURE : DARWIN_KERN_INVALID_ADDRESS;
        }
        if (capacity < sizeof(DarwinMachStatusReply)) return MACH_RECEIVE_TOO_LARGE;
        DarwinMachStatusReply r = {.header = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                                              .local_port = local, .id = 4902}, .ndr = {[4] = 1}, .result = rc, .trailer_size = 8};
        return guest_copy_out(memory, receive_address, &r, sizeof(r)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    if (id == 4803 || id == 4809 || id == 4810) { // inherit, msync, behavior_set
        if (capacity < sizeof(DarwinMachStatusReply)) return MACH_RECEIVE_TOO_LARGE;
        DarwinMachStatusReply r = {.header = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                                              .local_port = local, .id = id + 100}, .ndr = {[4] = 1}, .result = 0, .trailer_size = 8};
        return guest_copy_out(memory, receive_address, &r, sizeof(r)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    if ((id == 4807 || id == 4808) && sent == 56) { // mach_vm_copy / mach_vm_read_overwrite
        uint64_t src = 0, sz = 0, dst = 0;
        memcpy(&src, req + 32, 8);
        memcpy(&sz, req + 40, 8);
        memcpy(&dst, req + 48, 8);
        uint32_t rc = 0;
        if (sz) {
            void *tmp = malloc(sz <= (64u << 20) ? (size_t)sz : 0);
            if (!tmp) rc = DARWIN_KERN_NO_SPACE;
            else {
                if (guest_copy_in(memory, src, tmp, (size_t)sz) || guest_copy_out(memory, dst, tmp, (size_t)sz))
                    rc = DARWIN_KERN_INVALID_ADDRESS;
                free(tmp);
            }
        }
        if (id == 4807) {
            if (capacity < sizeof(DarwinMachStatusReply)) return MACH_RECEIVE_TOO_LARGE;
            DarwinMachStatusReply r = {.header = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                                                  .local_port = local, .id = 4907}, .ndr = {[4] = 1}, .result = rc, .trailer_size = 8};
            return guest_copy_out(memory, receive_address, &r, sizeof(r)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
        }
        uint64_t out_sz = rc ? 0 : sz;
        uint8_t out_buf[52] = {0};
        DarwinMachHeader hdr = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = 44, .local_port = local, .id = 4908};
        if (capacity < sizeof(out_buf)) return MACH_RECEIVE_TOO_LARGE;
        memcpy(out_buf, &hdr, 24);
        out_buf[28] = 1;
        memcpy(out_buf + 32, &rc, 4);
        memcpy(out_buf + 36, &out_sz, 8);
        uint32_t trailer[2] = {0, 8};
        memcpy(out_buf + 44, trailer, 8);
        return guest_copy_out(memory, receive_address, out_buf, sizeof(out_buf)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    if ((id == 4812 || id == 4818) && sent >= 48) { // machine_attribute / purgable_control
        uint32_t val = 0;
        memcpy(&val, req + sent - 4, 4);
        uint8_t out_buf[48] = {0};
        DarwinMachHeader hdr = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = 40, .local_port = local, .id = id + 100};
        if (capacity < sizeof(out_buf)) return MACH_RECEIVE_TOO_LARGE;
        memcpy(out_buf, &hdr, 24);
        out_buf[28] = 1;
        memcpy(out_buf + 36, &val, 4);
        uint32_t trailer[2] = {0, 8};
        memcpy(out_buf + 40, trailer, 8);
        return guest_copy_out(memory, receive_address, out_buf, sizeof(out_buf)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    if (id == 4820 && sent == 56) { // mach_vm_page_range_query
        uint64_t addr = 0, sz = 0, disp_addr = 0, disp_cnt = 0;
        memcpy(&addr, req + 32, 8);
        memcpy(&sz, req + 40, 8);
        memcpy(&disp_addr, req + 48, 8);
        uint64_t pages = memory->page_size ? (sz + memory->page_size - 1) / memory->page_size : 0;
        disp_cnt = pages;
        uint32_t rc = 0;
        if (disp_addr && pages && pages <= (1u << 20)) {
            uint32_t *disps = calloc((size_t)pages, sizeof(uint32_t));
            if (!disps) rc = DARWIN_KERN_NO_SPACE;
            else {
                for (uint64_t i = 0; i < pages; ++i) {
                    size_t idx;
                    if (mm_find_region(memory, addr + i * memory->page_size, &idx)) disps[i] = 1u;
                }
                if (guest_copy_out(memory, disp_addr, disps, (size_t)pages * sizeof(uint32_t)))
                    rc = DARWIN_KERN_INVALID_ADDRESS;
                free(disps);
            }
        }
        uint8_t out_buf[52] = {0};
        DarwinMachHeader hdr = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = 44, .local_port = local, .id = 4920};
        if (capacity < sizeof(out_buf)) return MACH_RECEIVE_TOO_LARGE;
        memcpy(out_buf, &hdr, 24);
        out_buf[28] = 1;
        memcpy(out_buf + 32, &rc, 4);
        memcpy(out_buf + 36, &disp_cnt, 8);
        uint32_t trailer[2] = {0, 8};
        memcpy(out_buf + 44, trailer, 8);
        return guest_copy_out(memory, receive_address, out_buf, sizeof(out_buf)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    return DARWIN_MACH_SEND_INVALID_DEST;
}

// The initial thread has a reserved name. Give it the same port accounting
// as pthread and workqueue threads without changing the name seen by libpthread.
static DarwinPort *darwin_thread_right(DarwinAbiState *state, uint32_t name) {
    DarwinPort *port = darwin_port(state, name);
    if (!port && name == DARWIN_THREAD_SELF) {
        uint32_t allocated = kernel_darwin_thread_port(state);
        if (!allocated) return NULL;
        port = darwin_port(state, allocated);
        port->name = name;
    }
    return port && port->kind == DARWIN_PORT_THREAD ? port : NULL;
}

static int darwin_task_threads(KernelTask *task, uint64_t address, uint32_t local, uint32_t sent, uint32_t capacity) {
    typedef struct {
        DarwinMachHeader header;
        uint32_t descriptors;
        DarwinMachOolDescriptor ports;
        uint8_t ndr[8];
        uint32_t count, trailer_type, trailer_size;
    } ThreadsReply;
    _Static_assert(offsetof(ThreadsReply, trailer_type) == 56, "task_threads MIG reply");
    if (sent != sizeof(DarwinMachHeader) || capacity < sizeof(ThreadsReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    DarwinAbiState *state = &task->process->darwin;
    const GuestMemory *memory = task->process->memory;
    kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
    uint32_t count = 0;
    for (KernelTask *t = task->process->tasks; t; t = t->next_task)
        if (!t->exiting) ++count;
    uint32_t *names = count ? malloc(count * sizeof(*names)) : NULL;
    uint32_t n = 0;
    if (names) {
        for (KernelTask *t = task->process->tasks; t && n < count; t = t->next_task) {
            if (t->exiting) continue;
            names[n++] = t->darwin.self_port ? t->darwin.self_port : DARWIN_THREAD_SELF;
        }
    }
    kernel_lock_release(task);
    if (!names || n != count) {
        free(names);
        return DARWIN_KERN_NO_SPACE;
    }

    uint64_t bytes = count * sizeof(*names);
    uint64_t size = (bytes + memory->page_size - 1) & ~(uint64_t)(memory->page_size - 1);
    GuestSyscall map = {.number = 222, .args = {0, size, DARWIN_PROT_DEFAULT,
                                               2 | LINUX_MAP_ANONYMOUS, UINT64_MAX, 0}};
    int64_t mapped = kernel_darwin_linux_syscall(task, &map).value;
    if (mapped < 0) {
        free(names);
        return DARWIN_KERN_NO_SPACE;
    }
    // Mapping drops the ABI lock. A captured thread may have exited in
    // the interim, in which case its right is delivered as MACH_PORT_DEAD.
    for (uint32_t i = 0; i < count; ++i) {
        DarwinPort *port = darwin_thread_right(state, names[i]);
        if (!port) names[i] = UINT32_MAX;
        else if (port->send_refs == UINT16_MAX) {
            free(names);
            darwin_mach_unmap(task, (uint64_t)mapped, size);
            return DARWIN_KERN_NO_SPACE;
        }
    }
    ThreadsReply reply = {
        .header = {.bits = 0x80000000u | 18u << 8, .size = offsetof(ThreadsReply, trailer_type),
                   .local_port = local, .id = 3502},
        .descriptors = 1,
        .ports = {.address = (uint64_t)mapped, .deallocate = 1, .pad = MACH_MOVE_SEND, .type = 2, .size = count},
        .ndr = {[4] = 1}, .count = count, .trailer_size = 8,
    };
    // The mmap syscall released the MM lock before reacquiring the Mach
    // lock. Keep the region list stable for both copies, including the
    // writable-range checks, while other threads can run BSD mmap/munmap.
    kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
    int error = guest_copy_out(memory, (uint64_t)mapped, names, bytes) ||
                guest_copy_out(memory, address, &reply, sizeof(reply));
    kernel_lock_release(task);
    if (error) {
        darwin_mach_unmap(task, (uint64_t)mapped, size);
    } else {
        for (uint32_t i = 0; i < count; ++i)
            if (names[i] != UINT32_MAX) ++darwin_port(state, names[i])->send_refs;
    }
    free(names);
    return error ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
}

static int darwin_mach_rpc(KernelTask *task, const DarwinHost *darwin, const uint64_t args[8]) {
    const GuestMemory *memory = task->process->memory;
    DarwinAbiState *state = &task->process->darwin;
    const uint32_t local = (uint32_t)(args[3] >> 32), receive = (uint32_t)(args[5] >> 32);
    const uint32_t destination = (uint32_t)args[3], id = (uint32_t)(args[4] >> 32);
    uint32_t sent = (uint32_t)(args[2] >> 32), capacity = (uint32_t)args[6];
    const uint32_t options = (uint32_t)args[1];
    uint64_t send_address = args[0], receive_address = args[0];
    int vector = (args[1] & UINT64_C(0x100000000)) != 0;
    if (vector) {
        struct { uint64_t data, receive; uint32_t sent, capacity; } message;
        if (((options & MACH_SEND) && (sent == 0 || sent > 2)) ||
            ((options & MACH_RECEIVE) && (capacity == 0 || capacity > 2)) ||
            guest_copy_in(memory, args[0], &message, sizeof(message))) return MACH_SEND_INVALID_DATA;
        send_address = message.data;
        receive_address = message.receive ? message.receive : message.data;
        sent = message.sent;
        capacity = message.capacity;
    }
    if ((options & 3) == MACH_RECEIVE)
        return darwin_mach_receive_wait(task, darwin, receive, receive_address, capacity, options, (uint32_t)args[7]);
    const uint32_t bits = (uint32_t)args[2] | ((uint32_t)args[5] ? 0x80000000u : 0u);
    DarwinPort *target = kernel_darwin_receive_port(state, destination);
    if ((options & MACH_SEND) && target) {
        DarwinMachHeader header = {.bits = bits, .size = sent, .remote_port = destination,
                                    .local_port = local, .voucher = (uint32_t)args[4], .id = (int32_t)id};
        int result = header.bits & 0x80000000u ? darwin_mach_send_wait(task, darwin, target, send_address, header,
                                                                      options, (uint32_t)args[7]) :
                                                  darwin_mach_send_local(task, darwin, target, send_address, header,
                                                                         options, (uint32_t)args[7]);
        if (result || !(options & MACH_RECEIVE)) return result;
        return darwin_mach_receive_wait(task, darwin, receive, receive_address, capacity, options, (uint32_t)args[7]);
    }
    DarwinPort *server = darwin_port(state, destination);
    // Resolve the destination before validating the synchronous RPC shape.
    // A destroyed name may already have lost its last dead-name reference.
    // Fixed kernel ports do not occupy a slot in the dynamic name table.
    if ((options & MACH_SEND) && !server && destination != DARWIN_TASK_SELF && destination != DARWIN_THREAD_SELF) {
        const uint32_t *refs = darwin_system_send_refs(state, destination);
        if (!refs || !*refs) {
            state->missing_destination = (DarwinSendFailure){
                args[1], state->missing_destination.count + 1, destination, id, -1,
            };
            return DARWIN_MACH_SEND_INVALID_DEST;
        }
    }
    if ((options & MACH_SEND) && server && server->kind == DARWIN_PORT_DEAD) {
        if (server->dead_name_notify || server->send_possible_notify)
            darwin_deliver_dead_name(task, darwin, server);
        return DARWIN_MACH_SEND_INVALID_DEST;
    }
    if ((options & MACH_SEND) && server && server->kind == DARWIN_PORT_REMOTE) {
        DarwinMachHeader header = {.bits = bits, .size = sent, .remote_port = destination,
                                    .local_port = local, .voucher = (uint32_t)args[4], .id = (int32_t)id};
        int result = darwin_mach_send_wait(task, darwin, server, send_address, header, options, (uint32_t)args[7]);
        if (result || !(options & MACH_RECEIVE)) return result;
        return darwin_mach_receive_wait(task, darwin, receive, receive_address, capacity, options, (uint32_t)args[7]);
    }
    DarwinPort *reply = darwin_port(state, local);
    if ((options & 3) == MACH_SEND && server && server->kind == DARWIN_PORT_SERVICE && server->send_refs) {
        if (local && (!reply || reply->kind != DARWIN_PORT_RECEIVE)) return MACH_SEND_INVALID_RIGHT;
        return darwin_service_rpc(task, darwin, server, reply, send_address, sent, 0, bits, options, id);
    }
    if ((args[1] & 3) != 3 || !reply || reply->kind != DARWIN_PORT_RECEIVE || local != receive)
        return DARWIN_KERN_NOT_SUPPORTED;
    if (destination == DARWIN_BOOTSTRAP && state->bootstrap_refs && !vector) {
        if (((id == DARWIN_BOOTSTRAP_LOOKUP || id == DARWIN_BOOTSTRAP_CHECK_IN) && (uint32_t)args[5] == 1) ||
            (id == DARWIN_BOOTSTRAP_XPC_LOOKUP && !(uint32_t)args[5]))
            return darwin_bootstrap_rpc(task, darwin, args[0], reply, sent, capacity, options);
        if (id == 708 && sent == sizeof(DarwinMachHeader) && capacity >= sizeof(DarwinMachPortReply)) {
            // iOS Simulator launchd_sim bootstrap check-in (MIG 708 -> 808):
            // return a fresh receive right so launchd_sim can register it as its simulator bootstrap port.
            uint32_t sim_port = darwin_receive_port(state, 0, 5, 0);
            if (!sim_port) return DARWIN_KERN_NO_SPACE;
            DarwinMachPortReply response = {
                .header = {.bits = 0x80000000u | (18u << 8),
                           .size = offsetof(DarwinMachPortReply, trailer_type),
                           .local_port = local, .id = 808},
                .descriptors = 1,
                .port = sim_port, .disposition = MACH_MOVE_RECEIVE,
                .trailer_size = 8,
            };
            if (guest_copy_out(memory, args[0], &response, sizeof(response))) {
                DarwinPort *p = darwin_port(state, sim_port);
                if (p) *p = (DarwinPort){0};
                return DARWIN_KERN_INVALID_ADDRESS;
            }
            return DARWIN_KERN_SUCCESS;
        }
        if ((id & 0xf0000000u) == 0x40000000u)
            return darwin_bootstrap_error(task, darwin, args[0], reply, capacity, options,
                                          DARWIN_BOOTSTRAP_UNKNOWN_SERVICE);
    }
    if (server && server->kind == DARWIN_PORT_SERVICE && server->send_refs && send_address == receive_address)
        return darwin_service_rpc(task, darwin, server, reply, send_address, sent, capacity, bits, options, id);
    if (vector) return DARWIN_KERN_NOT_SUPPORTED;
    if (server && server->kind == DARWIN_PORT_IOKIT && server->send_refs)
        return darwin_iokit_rpc(task, darwin, server, args[0], local, id, sent, capacity);
    if (server && server->kind == DARWIN_PORT_TASK_ID_TOKEN && server->send_refs && id == 3458)
        return darwin_task_identity_token_rpc(task, server, args[0], local, id, sent, capacity);
    if (server && server->kind == DARWIN_PORT_VOUCHER && server->send_refs && id == 5403)
        return darwin_voucher_rpc(memory, args[0], local, sent, capacity);
    if ((id == 3420 || id == 3421) && (destination == DARWIN_TASK_SELF ||
        (server && server->kind == DARWIN_PORT_TASK_NAME && server->send_refs))) {
        unsigned held = task->locks_held;
        kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
        int status = darwin_task_policy(task, destination == DARWIN_TASK_SELF ? NULL : server,
                                        args[0], local, sent, capacity, id);
        kernel_lock_narrow(task, held);
        return status;
    }
    if ((id == 3605 || id == 3606) &&
        (destination == DARWIN_THREAD_SELF ||
         (server && server->kind == DARWIN_PORT_THREAD && server->send_refs))) {
        if (sent != sizeof(DarwinMachHeader) || capacity < sizeof(DarwinMachStatusReply))
            return DARWIN_KERN_INVALID_ARGUMENT;
        KernelTask *target = NULL;
        for (KernelTask *t = task->process->tasks; t; t = t->next_task) {
            if (t->exiting) continue;
            uint32_t tport = t->darwin.self_port ? t->darwin.self_port : DARWIN_THREAD_SELF;
            if (tport == destination) { target = t; break; }
        }
        int32_t rc = DARWIN_KERN_INVALID_ARGUMENT;
        if (target) {
            if (id == 3605) { // thread_suspend
                ++target->darwin.suspend_count;
                rc = DARWIN_KERN_SUCCESS;
                if (target == task && darwin && darwin->unlock_before_wait && darwin->lock_after_wait) {
                    KernelThreadBlocker blocker;
                    kernel_blocker_init(&blocker);
                    task->darwin.suspend_blocker = &blocker;
                    while (task->darwin.suspend_count > 0 && !__atomic_load_n(&task->exiting, __ATOMIC_ACQUIRE)) {
                        kernel_darwin_wait_unlock(task, darwin);
                        int woke = kernel_blocker_wait_interruptible(&blocker, -1);
                        kernel_darwin_wait_lock(task, darwin);
                        if (woke == -LINUX_EINTR && __atomic_load_n(&task->exiting, __ATOMIC_ACQUIRE)) break;
                    }
                    task->darwin.suspend_blocker = NULL;
                    kernel_blocker_destroy(&blocker);
                }
            } else { // thread_resume
                if (!target->darwin.suspend_count) {
                    rc = DARWIN_KERN_FAILURE;
                } else {
                    --target->darwin.suspend_count;
                    if (!target->darwin.suspend_count && target->darwin.suspend_blocker)
                        kernel_blocker_signal((KernelThreadBlocker *)target->darwin.suspend_blocker, 0);
                    rc = DARWIN_KERN_SUCCESS;
                }
            }
        }
        DarwinMachStatusReply reply = {
            .header = {.bits = 18u << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                       .local_port = local, .id = id + 100},
            .ndr = {[4] = 1},
            .result = rc,
            .trailer_size = 8,
        };
        return guest_copy_out(memory, receive_address, &reply, sizeof(reply)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    if ((id == 3613 || id == 3614 || id == 3615 || id == 3617 || id == 3618) &&
        (destination == DARWIN_THREAD_SELF ||
         (server && server->kind == DARWIN_PORT_THREAD && server->send_refs))) {
        if (id == 3613) return darwin_exception_ports_set(memory, args[0], local, capacity, id);
        if (id == 3614 || id == 3615) return darwin_exception_ports_get(memory, args[0], local, sent, capacity, id);
        unsigned held = task->locks_held;
        kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
        int status = darwin_thread_policy(task, args[0], local, sent, capacity, id);
        kernel_lock_narrow(task, held);
        return status;
    }
    if (server && server->kind == DARWIN_PORT_TASK_NAME && server->send_refs) {
        if (id == 3405) return darwin_task_info(task, server, args[0], local, sent, capacity);
        if (id == 3457 || id == 3458)
            return darwin_task_identity_token_rpc(task, server, args[0], local, id, sent, capacity);
        if (id == 4811)
            return darwin_remote_map_rpc(task, darwin, server, send_address, receive_address, local, sent, capacity);
        if (darwin && darwin->diag_log)
            darwin->diag_log("task_name_unsupported_mig", id, server->watch_pid, sent);
        return DARWIN_KERN_NOT_SUPPORTED;
    }
    if (destination == DARWIN_TASK_SELF && id == 3207)
        return darwin_port_get_refs(task, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3209)
        return darwin_port_peek(task, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3215)
        return darwin_port_extract_right(task, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3218)
        return darwin_port_set_attributes(task, darwin, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3228)
        return darwin_port_context_reply(task, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3229)
        return darwin_port_set_context(task, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3240)
        return darwin_port_is_connection_for_service(memory, state, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3242)
        return darwin_port_assert_guard(memory, state, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3402)
        return darwin_task_threads(task, receive_address, local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3403)
        return darwin_register_ports(task, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3404)
        return darwin_lookup_registered_ports(memory, state, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3405)
        return darwin_task_info(task, NULL, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3409)
        return darwin_task_special_port(task, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3410)
        return darwin_set_special_port(task, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3413)
        return darwin_exception_ports_set(memory, args[0], local, capacity, id);
    if (destination == DARWIN_TASK_SELF && (id == 3414 || id == 3415))
        return darwin_exception_ports_get(memory, args[0], local, sent, capacity, id);
    if (destination == DARWIN_TASK_SELF && id == 3418)
        return darwin_semaphore_create(task, memory, state, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3419)
        return darwin_semaphore_destroy(memory, state, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && (id == 3457 || id == 3458))
        return darwin_task_identity_token_rpc(task, NULL, args[0], local, id, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 4811)
        return darwin_memory_entry_rpc(task, darwin, send_address, receive_address, local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 4813)
        return darwin_remap_rpc(task, darwin, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 4817)
        return darwin_make_entry_rpc(task, darwin, send_address, receive_address, local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && (id == 4801 || id == 4802 || id == 4803 || id == 4807 ||
                                            id == 4808 || id == 4809 || id == 4810 || id == 4812 ||
                                            id == 4815 || id == 4816 || id == 4818 || id == 4820))
        return darwin_mach_vm_rpc(task, send_address, receive_address, local, id, sent, capacity);
    if (destination == DARWIN_TASK_SELF && (id == 8000 || id == 8001))
        return darwin_restartable_rpc(task, darwin, args[0], local, id, sent, capacity);
    if (destination == DARWIN_HOST_SELF && state->host_refs) {
        if (id == DARWIN_IO_MAIN_PORT) return darwin_iokit_rpc(task, darwin, NULL, args[0], local, id, sent, capacity);
        if (id == 200) return darwin_host_info_rpc(task, darwin, send_address, receive_address, local, sent, capacity);
        if (id == 217)
            return darwin_calendar_rpc(task, send_address, receive_address, local, sent, capacity);
        if (id == 216 || id == 219)
            return darwin_host_statistics_rpc(memory, darwin, send_address, receive_address, local, sent, capacity, (int32_t)id);
        if (id == 202) { // host_page_size
            struct {
                DarwinMachHeader header;
                uint8_t ndr[8];
                int32_t ret;
                uint32_t page_size;
                uint32_t trailer_type, trailer_size;
            } reply = {
                .header = {.bits = 18u << 8, .size = 40, .local_port = local, .id = 302},
                .ndr = {[4] = 1}, .page_size = (uint32_t)memory->page_size, .trailer_size = 8,
            };
            if (capacity < sizeof(reply)) return DARWIN_KERN_INVALID_ARGUMENT;
            return guest_copy_out(memory, args[0], &reply, sizeof(reply)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
        }
        if (id == 206) return darwin_host_clock_rpc(memory, state, args[0], local, sent, capacity);
        if (id == 212) return darwin_host_special_port(task, args[0], local, sent, capacity);
        if (id == 225) { // host_set_atm_diagnostic_flag
            if (capacity < sizeof(DarwinMachStatusReply)) return DARWIN_KERN_INVALID_ARGUMENT;
            const DarwinMachStatusReply reply = {
                .header = {.bits = 18u << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                           .local_port = local, .id = 325},
                .ndr = {[4] = 1}, .trailer_size = 8,
            };
            return guest_copy_out(memory, args[0], &reply, sizeof(reply)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
        }
        if (id == 412) return darwin_host_special_port(task, args[0], local, sent, capacity);
        if (id == 413) return darwin_set_host_special_port(task, args[0], local, sent, capacity);
        if (id == 414) return darwin_exception_ports_set(memory, args[0], local, capacity, id);
        if (id == 415 || id == 416) return darwin_exception_ports_get(memory, args[0], local, sent, capacity, id);
        return DARWIN_KERN_NOT_SUPPORTED;
    }
    if (destination >= DARWIN_SYSTEM_CLOCK && destination <= DARWIN_CALENDAR_CLOCK &&
        state->clock_refs[destination - DARWIN_SYSTEM_CLOCK]) {
        if (id == 1000) return darwin_clock_time_rpc(memory, args[0], destination, local, sent, capacity);
        return DARWIN_KERN_NOT_SUPPORTED;
    }
    return DARWIN_MACH_SEND_INVALID_DEST;
}

static int64_t darwin_mach_unmap(KernelTask *task, uint64_t start, uint64_t size) {
    if (!size) return 0;
    GuestSyscall call = {.number = 215, .args = {start, size}};
    return kernel_darwin_linux_syscall(task, &call).value;
}

static int darwin_iokit_port_mod_refs(KernelTask *task, const DarwinHost *darwin,
                                     const uint64_t args[6]) {
    DarwinAbiState *state = &task->process->darwin;
    const DarwinPort *port = darwin_port(state, (uint32_t)args[1]);
    if (args[0] == DARWIN_TASK_SELF && !args[2] && port && port->send_refs &&
        port->kind == DARWIN_PORT_IOKIT && port->iokit_object == IO_SURFACE_CLIENT &&
        (int32_t)args[3] == -(int32_t)port->send_refs &&
        kernel_darwin_surface_drop(task, port->name, 0)) return DARWIN_KERN_FAILURE;
    return darwin_port_mod_refs(state, darwin, args);
}

enum { PSYNCH_FIRST_FIT = 0x80, PSYNCH_FAIR_SHARE = 0x40 };

static unsigned darwin_mutex_policy(uint64_t flags) {
    enum { SHARED = 0x10, POLICY_MASK = 0x1c0 };
    unsigned policy = (unsigned)flags & POLICY_MASK;
    if ((flags & SHARED) || (policy != PSYNCH_FIRST_FIT && policy != PSYNCH_FAIR_SHARE)) return 0;
    return policy;
}

// The ABI lock protects the queues. Check the mapping of both words under
// one MM read lock before taking the ABI lock. The queues only use addresses
// as keys and never dereference them while dropping a mutex or going to sleep.
static int darwin_psynch_word(const GuestMemory *memory, uint64_t address) {
    return address && guest_memory_prefix(memory, (GuestAddress){address}, 8, GUEST_READ | GUEST_WRITE) == 8;
}

static int darwin_psynch_validate(KernelTask *task, const DarwinHost *darwin, int64_t number, const uint64_t args[8]) {
    if ((number == 301 || number == 302) && !darwin_mutex_policy(args[4])) return -LINUX_EOPNOTSUPP;
    if ((number == 301 || number == 302 || number == 305) &&
        (!darwin->unlock_before_wait || !darwin->lock_after_wait)) return -LINUX_EOPNOTSUPP;
    const GuestMemory *memory = task->process->memory;
    kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
    int valid = darwin_psynch_word(memory, args[0]) &&
                (number != 305 || !args[3] || darwin_psynch_word(memory, args[3]));
    kernel_lock_release(task);
    return valid ? 0 : -LINUX_EFAULT;
}

typedef struct DarwinMutexWait {
    struct DarwinMutexWait *next;
    KernelThreadBlocker blocker;
    uint32_t generation, result;
} DarwinMutexWait;

static int64_t darwin_mutex_wait_or_drop(KernelTask *task, const DarwinHost *darwin, const uint64_t args[8], int drop) {
    enum { LOCKED = 3, TICKET = 0x100 };
    const uint32_t mask = UINT32_C(0xffffff00);
    unsigned policy = darwin_mutex_policy(args[4]);
    if (!policy) return -LINUX_EOPNOTSUPP;

    DarwinMutexQueue *slots = task->process->darwin.mutexes;
    DarwinMutexQueue *queue = NULL, *empty = NULL;
    for (size_t i = 0; i < sizeof(task->process->darwin.mutexes) / sizeof(*slots); ++i) {
        if (slots[i].address == args[0]) { queue = &slots[i]; break; }
        if (!slots[i].address && !empty) empty = &slots[i];
    }
    if (!queue) {
        if (!empty) return -LINUX_ENOMEM;
        queue = empty;
        queue->address = args[0];
    }

    uint32_t generation = (uint32_t)args[1] & mask;
    if (drop) {
        uint32_t next = ((uint32_t)args[2] + TICKET) & mask;
        DarwinMutexWait **waiter = &queue->waiters;
        while (*waiter && policy == PSYNCH_FAIR_SHARE && (*waiter)->generation != next) waiter = &(*waiter)->next;
        if (*waiter) {
            DarwinMutexWait *ready = *waiter;
            *waiter = ready->next;
            ready->result = generation | LOCKED;
            kernel_blocker_signal(&ready->blocker, 0);
        } else {
            // The unlock can reach the kernel before the userspace waiter enters it.
            queue->grant = next;
            ++queue->grants;
        }
        if (!queue->waiters && !queue->grants) *queue = (DarwinMutexQueue){0};
        return 0;
    }

    if (queue->grants && (policy == PSYNCH_FIRST_FIT || generation == queue->grant)) {
        --queue->grants;
        if (!queue->waiters && !queue->grants) *queue = (DarwinMutexQueue){0};
        return generation | LOCKED;
    }
    DarwinMutexWait wait = {.generation = generation};
    kernel_blocker_init(&wait.blocker);
    DarwinMutexWait **tail = &queue->waiters;
    while (*tail) tail = &(*tail)->next;
    *tail = &wait;
    kernel_darwin_wait_unlock(kernel_current, darwin);
    int status = kernel_blocker_wait_interruptible(&wait.blocker, -1);
    kernel_darwin_wait_lock(kernel_current, darwin);
    if (!wait.result) {
        DarwinMutexWait **entry = &queue->waiters;
        while (*entry != &wait) entry = &(*entry)->next;
        *entry = wait.next;
        if (!queue->waiters && !queue->grants) *queue = (DarwinMutexQueue){0};
    }
    kernel_blocker_destroy(&wait.blocker);
    return wait.result ? (int64_t)wait.result : status;
}

typedef struct DarwinCondWait {
    struct DarwinCondWait *next;
    KernelThreadBlocker blocker;
    uint32_t seq;
    int signaled;
} DarwinCondWait;

static DarwinCondQueue *darwin_cond_queue(DarwinAbiState *state, uint64_t address) {
    DarwinCondQueue *slots = state->conds, *empty = NULL;
    for (size_t i = 0; i < sizeof(state->conds) / sizeof(*slots); ++i) {
        if (slots[i].address == address) return &slots[i];
        if (!slots[i].address && !empty) empty = &slots[i];
    }
    if (!empty) return NULL;
    empty->address = address;
    return empty;
}

static int64_t darwin_cond_wait(KernelTask *task, const DarwinHost *darwin, const uint64_t args[8]) {
    enum { INC = 0x100u, MASK = 0xffffff00u, CBIT = 0x1u };
    if (args[3]) {
        uint64_t margs[8] = {args[3], (uint32_t)args[4], (uint32_t)(args[4] >> 32), 0, args[5], 0, 0, 0};
        darwin_mutex_wait_or_drop(task, darwin, margs, 1);
    }
    DarwinCondQueue *queue = darwin_cond_queue(&task->process->darwin, args[0]);
    if (!queue) return -LINUX_ENOMEM;
    uint32_t cgen = (uint32_t)args[1] & MASK;
    uint32_t csgen = (uint32_t)(args[1] >> 32) & MASK;
    if (!queue->lword && !queue->sword && !queue->waiters && !queue->preposts) {
        queue->lword = cgen;
        queue->sword = csgen;
    } else if ((int32_t)(cgen - queue->lword) > 0) {
        queue->lword = cgen;
    }
    if (queue->preposts) {
        --queue->preposts;
        if (!queue->waiters && !queue->preposts && queue->lword == queue->sword)
            *queue = (DarwinCondQueue){0};
        return 0;
    }
    int64_t deadline = -1;
    int64_t sec = (int64_t)args[6];
    uint32_t nsec = (uint32_t)args[7];
    if (sec > 0 || (sec == 0 && nsec > 0)) {
        if (nsec >= 1000000000u) return -LINUX_EINVAL;
        deadline = kernel_clock_monotonic_ns() + sec * 1000000000LL + (int64_t)nsec;
    }
    DarwinCondWait wait = {.seq = cgen};
    kernel_blocker_init(&wait.blocker);
    DarwinCondWait **tail = &queue->waiters;
    while (*tail) tail = &(*tail)->next;
    *tail = &wait;
    kernel_darwin_wait_unlock(kernel_current, darwin);
    int status = kernel_blocker_wait_interruptible(&wait.blocker, deadline);
    kernel_darwin_wait_lock(kernel_current, darwin);
    if (!wait.signaled) {
        DarwinCondWait **entry = &queue->waiters;
        while (*entry && *entry != &wait) entry = &(*entry)->next;
        if (*entry == &wait) *entry = wait.next;
        queue->sword += INC;
        if (queue->lword == queue->sword && !queue->waiters && !queue->preposts)
            *queue = (DarwinCondQueue){0};
        kernel_blocker_destroy(&wait.blocker);
        return status == -LINUX_ETIMEDOUT ? -LINUX_ETIMEDOUT : -LINUX_EINTR;
    }
    kernel_blocker_destroy(&wait.blocker);
    return 0;
}

typedef struct DarwinRwlockWait {
    struct DarwinRwlockWait *next;
    KernelThreadBlocker blocker;
    uint32_t lseq;
    int is_write;
    uint32_t result;
} DarwinRwlockWait;

static DarwinRwlockQueue *darwin_rwlock_queue(DarwinAbiState *state, uint64_t address) {
    DarwinRwlockQueue *slots = state->rwlocks, *empty = NULL, *reusable = NULL;
    for (size_t i = 0; i < sizeof(state->rwlocks) / sizeof(*slots); ++i) {
        if (slots[i].address == address) return &slots[i];
        if (!slots[i].address && !empty) empty = &slots[i];
        if (!slots[i].waiters && !slots[i].writer_active && !reusable) reusable = &slots[i];
    }
    DarwinRwlockQueue *slot = empty ? empty : reusable;
    if (!slot) return NULL;
    *slot = (DarwinRwlockQueue){.address = address};
    return slot;
}

static void darwin_rwlock_advance_useq(DarwinRwlockQueue *queue, uint32_t useq) {
    if (!queue->has_useq || (int32_t)(useq - queue->useq) > 0) {
        queue->useq = useq;
        queue->has_useq = 1;
    }
    if (queue->writer_active && (int32_t)(queue->useq - queue->writer_lseq) >= 0) {
        queue->writer_active = 0;
    }
}

static void darwin_rwlock_dispatch(DarwinRwlockQueue *queue) {
    enum { RWL_KBIT = 0x1u, RWL_EBIT = 0x2u, RWL_INC = 0x100u };
    if (queue->writer_active || !queue->waiters) return;
    DarwinRwlockWait *head = queue->waiters;
    if (head->is_write) {
        if (queue->has_useq && (int32_t)(queue->useq - (head->lseq - RWL_INC)) >= 0) {
            queue->waiters = head->next;
            head->next = NULL;
            queue->writer_active = 1;
            queue->read_mode = 0;
            queue->writer_lseq = head->lseq;
            head->result = RWL_KBIT | RWL_EBIT;
            kernel_blocker_signal(&head->blocker, 0);
        }
    } else {
        while (queue->waiters && !queue->waiters->is_write) {
            DarwinRwlockWait *r = queue->waiters;
            queue->waiters = r->next;
            r->next = NULL;
            queue->read_mode = 1;
            r->result = RWL_KBIT;
            kernel_blocker_signal(&r->blocker, 0);
        }
    }
}

static int64_t darwin_rwlock_op(KernelTask *task, const DarwinHost *darwin,
                                int64_t number, const uint64_t args[8]) {
    enum { RWL_KBIT = 0x1u, RWL_EBIT = 0x2u, RWL_WBIT = 0x4u, RWL_SEQ_MASK = 0xffffff00u, RWL_INC = 0x100u };
    uint64_t address = args[0];
    if (!address) return -LINUX_EINVAL;
    DarwinAbiState *state = &task->process->darwin;
    DarwinRwlockQueue *queue = darwin_rwlock_queue(state, address);
    if (!queue) return -LINUX_ENOMEM;

    uint32_t lgen = (uint32_t)args[1];
    uint32_t ugen = (uint32_t)args[2];
    uint32_t lseq = lgen & RWL_SEQ_MASK;
    uint32_t useq = ugen & RWL_SEQ_MASK;
    darwin_rwlock_advance_useq(queue, useq);

    if (number == 308 || number == 309 || number == 299) { // unlock, unlock2, downgrade
        queue->writer_active = 0;
        if (number == 299) queue->read_mode = 1;
        else if (queue->has_useq && (int32_t)(queue->useq - lseq) >= 0) queue->read_mode = 0;
        darwin_rwlock_dispatch(queue);
        return 0;
    }

    // Advancing useq from this caller's ugen may satisfy an already-queued writer.
    darwin_rwlock_dispatch(queue);

    int is_write = (number == 307 || number == 298 || number == 300);
    if (is_write) {
        int earlier_waiter = queue->waiters && (int32_t)(queue->waiters->lseq - lseq) < 0;
        if (!queue->writer_active && !earlier_waiter &&
            queue->has_useq && (int32_t)(queue->useq - (lseq - RWL_INC)) >= 0) {
            queue->writer_active = 1;
            queue->read_mode = 0;
            queue->writer_lseq = lseq;
            return (int64_t)(RWL_KBIT | RWL_EBIT);
        }
    } else {
        int earlier_writer = 0;
        for (DarwinRwlockWait *w = queue->waiters; w; w = w->next) {
            if (w->is_write && (int32_t)(w->lseq - lseq) < 0) {
                earlier_writer = 1;
                break;
            }
        }
        if (!queue->writer_active && !earlier_writer &&
            (queue->read_mode || !(lgen & (RWL_EBIT | RWL_WBIT)) ||
             (queue->has_useq && (int32_t)(queue->useq - (lseq - RWL_INC)) >= 0))) {
            queue->read_mode = 1;
            return (int64_t)RWL_KBIT;
        }
    }

    if (!darwin->unlock_before_wait || !darwin->lock_after_wait) return -LINUX_EOPNOTSUPP;
    DarwinRwlockWait wait = {.lseq = lseq, .is_write = is_write};
    kernel_blocker_init(&wait.blocker);
    DarwinRwlockWait **pos = &queue->waiters;
    while (*pos && (int32_t)((*pos)->lseq - lseq) <= 0) pos = &(*pos)->next;
    wait.next = *pos;
    *pos = &wait;
    kernel_darwin_wait_unlock(kernel_current, darwin);
    int status = kernel_blocker_wait_interruptible(&wait.blocker, -1);
    kernel_darwin_wait_lock(kernel_current, darwin);
    if (!wait.result) {
        DarwinRwlockWait **entry = &queue->waiters;
        while (*entry && *entry != &wait) entry = &(*entry)->next;
        if (*entry == &wait) *entry = wait.next;
        kernel_blocker_destroy(&wait.blocker);
        return status ? status : -LINUX_EINTR;
    }
    kernel_blocker_destroy(&wait.blocker);
    return (int64_t)wait.result;
}

static int64_t darwin_cond_signal(KernelTask *task, const uint64_t args[8], int broadcast) {
    enum { INC = 0x100u, MASK = 0xffffff00u, CBIT = 0x1u, PBIT = 0x2u };
    DarwinCondQueue *queue = darwin_cond_queue(&task->process->darwin, args[0]);
    if (!queue) return -LINUX_ENOMEM;
    uint32_t cgen = (uint32_t)args[1] & MASK;
    uint32_t csgen = (uint32_t)(args[1] >> 32) & MASK;
    if (!queue->lword && !queue->sword && !queue->waiters && !queue->preposts) {
        queue->lword = cgen;
        queue->sword = csgen;
    } else if ((int32_t)(cgen - queue->lword) > 0) {
        queue->lword = cgen;
    }
    uint32_t updatebits = 0;
    if (broadcast) {
        while (queue->waiters) {
            DarwinCondWait *ready = queue->waiters;
            queue->waiters = ready->next;
            ready->signaled = 1;
            kernel_blocker_signal(&ready->blocker, 0);
            updatebits += INC;
        }
        uint32_t remaining = (queue->lword - (queue->sword + updatebits)) & MASK;
        if ((int32_t)remaining > 0) {
            queue->preposts += remaining >> 8;
            updatebits += remaining;
        }
    } else {
        if (queue->waiters) {
            DarwinCondWait *ready = queue->waiters;
            queue->waiters = ready->next;
            ready->signaled = 1;
            kernel_blocker_signal(&ready->blocker, 0);
            updatebits += INC;
        } else if (queue->lword != queue->sword) {
            ++queue->preposts;
            updatebits += INC;
        }
    }
    queue->sword += updatebits;
    if (queue->lword == queue->sword) {
        updatebits |= CBIT;
        if (!queue->waiters && !queue->preposts) *queue = (DarwinCondQueue){0};
    } else if (!queue->waiters && queue->preposts) {
        updatebits |= PBIT;
    }
    return updatebits;
}

static int darwin_ulock_owner_error(KernelTask *task, uint64_t address, uint32_t expected) {
    if (!expected) return 0;
    uint32_t word;
    if (guest_copy_in(task->process->memory, address, &word, sizeof(word))) return -LINUX_EFAULT;
    if (word != expected) return 0;
    // The low two bits of an unfair-lock word are user-space flags. Mach port
    // names use both bits, so reconstruct the owner with | 3 as XNU does.
    uint32_t owner = word | 3u;
    if (owner == UINT32_MAX) return -LINUX_ESRCH;
    if (owner == DARWIN_THREAD_SELF) {
        // The initial thread's reserved name is materialized as a port only
        // when mach_thread_self or task_threads first asks for a send right.
        for (KernelTask *thread = task->process->tasks; thread; thread = thread->next_task)
            if (thread->tid == task->process->pid && !thread->exiting) return 0;
    }
    DarwinPort *port = darwin_port(&task->process->darwin, owner);
    return !port || port->kind != DARWIN_PORT_THREAD ? -LINUX_EOWNERDEAD : 0;
}

static int64_t darwin_ulock(KernelTask *task, const DarwinHost *darwin,
                            int64_t number, const uint64_t args[8]) {
    const unsigned operation = (uint32_t)args[0], opcode = operation & 255u;
    if (opcode != 1 && opcode != 2) return -LINUX_EOPNOTSUPP;
    GuestSyscall call = {.number = 98, .args = {args[1], KERNEL_FUTEX_PRIVATE_FLAG}};
    if (number == 516) {
        call.args[1] |= KERNEL_FUTEX_WAKE;
        // ulock_wait always returns 0 (no remaining-waiter count), so waking only one
        // waiter on UL_UNFAIR_LOCK can strand other waiters without the contended bit.
        call.args[2] = (opcode == 2 || (operation & 0x300u)) ? INT32_MAX : 1;
        int64_t result = kernel_darwin_linux_syscall(task, &call).value;
        return result == 0 ? -LINUX_ENOENT : (result < 0 ? result : 0);
    }
    if (opcode == 2) {
        int error = darwin_ulock_owner_error(task, args[1], (uint32_t)args[2]);
        if (error) return error;
    }
    if (args[3]) {
        if (!darwin->futex_wait_until) return -LINUX_EOPNOTSUPP;
        uint64_t timeout = number == 515 ? (uint64_t)(uint32_t)args[3] * 1000 : args[3];
        int64_t now = kernel_clock_monotonic_ns();
        int64_t until = timeout > (uint64_t)(INT64_MAX - now) ? INT64_MAX : now + (int64_t)timeout;
        KernelTimespec deadline = {.sec = until / 1000000000, .nsec = until % 1000000000};
        kernel_darwin_wait_unlock(task, darwin);
        int result = darwin->futex_wait_until(task->process->memory, args[1], (uint32_t)args[2], &deadline,
                                             (uint32_t)kernel_gettid(task));
        kernel_darwin_wait_lock(task, darwin);
        return result == -LINUX_EAGAIN ? 0 : result;
    }
    if (opcode == 2 && darwin->futex_wait_until) {
        // A dead owner cannot issue ulock_wake. Recheck periodically so waiters that
        // were already asleep when its thread exited do not remain blocked forever.
        for (;;) {
            int64_t until = kernel_clock_monotonic_ns() + 1000000000;
            KernelTimespec deadline = {.sec = until / 1000000000, .nsec = until % 1000000000};
            kernel_darwin_wait_unlock(task, darwin);
            int result = darwin->futex_wait_until(task->process->memory, args[1], (uint32_t)args[2],
                                                 &deadline, (uint32_t)kernel_gettid(task));
            kernel_darwin_wait_lock(task, darwin);
            if (result != -LINUX_ETIMEDOUT) return result == -LINUX_EAGAIN ? 0 : result;
            int error = darwin_ulock_owner_error(task, args[1], (uint32_t)args[2]);
            if (error) return error;
        }
    }
    call.args[1] |= KERNEL_FUTEX_WAIT;
    call.args[2] = (uint32_t)args[2];
    int64_t result = kernel_darwin_linux_syscall(task, &call).value;
    return result == -LINUX_EAGAIN ? 0 : result;
}

static int darwin_mach_vm(KernelTask *task, int64_t number, const uint64_t args[6]) {
    const GuestMemory *memory = task->process->memory;
    if (args[0] != DARWIN_TASK_SELF) return DARWIN_MACH_SEND_INVALID_DEST;
    const uint64_t mask = memory->page_size - 1;
    GuestSyscall call = {0};
    if (number == -10 || number == -15) { // mach_vm_allocate and anonymous mach_vm_map
        uint32_t flags = (uint32_t)args[number == -10 ? 3 : 4] & ~(uint32_t)DARWIN_VM_ALIAS_MASK;
        uint64_t protection = number == -10 ? DARWIN_PROT_DEFAULT : args[5];
        uint64_t alignment_mask = number == -10 || args[3] < mask ? mask : args[3];
        uint64_t address;
        if ((protection & ~(uint64_t)DARWIN_PROT_ALL) || !args[2] || args[2] > INT64_MAX - mask ||
            alignment_mask > INT64_MAX || ((alignment_mask + 1) & alignment_mask))
            return DARWIN_KERN_INVALID_ARGUMENT;
        if (guest_copy_in(memory, args[1], &address, sizeof(address)) ||
            guest_memory_prefix(memory, (GuestAddress){args[1]}, sizeof(address), GUEST_WRITE) != sizeof(address))
            return DARWIN_KERN_INVALID_ADDRESS;
        const uint64_t length = (args[2] + mask) & ~mask;
        const uint32_t allowed_flags = DARWIN_VM_FLAGS_RANDOM_ADDR | DARWIN_VM_FLAGS_PURGABLE |
                                       DARWIN_VM_FLAGS_MTE | 0x10u | 0x20u | 0x40u | 0x80u;
        if (number == -15 && (flags & ~allowed_flags) == DARWIN_VM_FLAGS_OVERWRITE) {
            // A fixed request can replace an existing anonymous guest mapping. Never pass a
            // fixed host address through for a range the guest has not already mapped.
            if ((address & alignment_mask) ||
                guest_memory_prefix(memory, (GuestAddress){address}, length, GUEST_ANONYMOUS) != length ||
                (address < args[1] + sizeof(address) && args[1] < address + length))
                return DARWIN_KERN_INVALID_ADDRESS;
            call = (GuestSyscall){.number = 222, .args = {address, length, protection,
                                  2 | DARWIN_MAP_FIXED | LINUX_MAP_ANONYMOUS, UINT64_MAX, 0}};
            int64_t mapped = kernel_darwin_linux_syscall(task, &call).value;
            return mapped < 0 ? DARWIN_KERN_NO_SPACE : DARWIN_KERN_SUCCESS;
        }
        if ((flags & ~allowed_flags) != DARWIN_VM_FLAGS_ANYWHERE)
            return DARWIN_KERN_NOT_SUPPORTED;
        const uint64_t padding = alignment_mask - mask;
        if (length > INT64_MAX - padding) return DARWIN_KERN_NO_SPACE;
        const uint64_t reservation = length + padding;
        uint64_t hint = flags & DARWIN_VM_FLAGS_RANDOM_ADDR ? 0 : address & ~alignment_mask;
        call = (GuestSyscall){.number = 222,
                              .args = {hint, reservation, protection, 2 | LINUX_MAP_ANONYMOUS, UINT64_MAX, 0}};
        int64_t mapped = kernel_darwin_linux_syscall(task, &call).value;
        if (mapped < 0) return DARWIN_KERN_NO_SPACE;
        const uint64_t start = (uint64_t)mapped;
        address = (start + alignment_mask) & ~alignment_mask;
        const uint64_t before = address - start, after = padding - before;
        if (darwin_mach_unmap(task, start, before)) {
            darwin_mach_unmap(task, start, reservation);
            return DARWIN_KERN_NO_SPACE;
        }
        if (darwin_mach_unmap(task, address + length, after)) {
            darwin_mach_unmap(task, address, length + after);
            return DARWIN_KERN_NO_SPACE;
        }
        if (!guest_copy_out(memory, args[1], &address, sizeof(address))) return DARWIN_KERN_SUCCESS;
        darwin_mach_unmap(task, address, length);
        return DARWIN_KERN_INVALID_ADDRESS;
    }

    if (number == -14) {
        if ((args[3] & ~UINT64_C(1)) || (args[4] & ~(uint64_t)(DARWIN_PROT_ALL | 0x10u)))
            return DARWIN_KERN_NOT_SUPPORTED;
        if (args[3]) return DARWIN_KERN_SUCCESS; // set_maximum
    }
    if (!args[2]) return DARWIN_KERN_SUCCESS;
    uint64_t prefix = args[1] & mask;
    if (args[2] > UINT64_MAX - prefix) return DARWIN_KERN_INVALID_ADDRESS;
    call = (GuestSyscall){.number = number == -12 ? 215 : 226,
                          .args = {args[1] - prefix, args[2] + prefix, args[4] & DARWIN_PROT_ALL}};
    int64_t result = kernel_darwin_linux_syscall(task, &call).value;
    if (result == 0) return DARWIN_KERN_SUCCESS;
    return result == -LINUX_EACCES ? DARWIN_KERN_PROTECTION_FAILURE : DARWIN_KERN_INVALID_ADDRESS;
}

// Boot arguments and process capacity describe this guest instance.
// Darwin numbers indexed by the corresponding signal in VMIA's common signal tables.
static const uint8_t darwin_signal_numbers[32] = {
    0, 1, 2, 3, 4, 5, 6, 10, 8, 9, 30, 11, 31, 13, 14, 15,
    7, 20, 19, 17, 18, 21, 22, 16, 24, 25, 26, 27, 28, 23, 29, 12,
};

int32_t kernel_darwin_wait_status(int32_t status) {
    unsigned signal = (unsigned)status & 0x7fu;
    if (signal < sizeof(darwin_signal_numbers)) return (status & ~0x7f) | darwin_signal_numbers[signal];
    return status;
}

uint64_t kernel_darwin_signal_mask(uint64_t value, int encode) {
    uint64_t mask = 0;
    for (unsigned linux_signal = 1; linux_signal < sizeof(darwin_signal_numbers); ++linux_signal) {
        unsigned darwin = darwin_signal_numbers[linux_signal];
        if (!darwin) continue;
        unsigned from = encode ? linux_signal : darwin, to = encode ? darwin : linux_signal;
        if (value & (UINT64_C(1) << (from - 1))) mask |= UINT64_C(1) << (to - 1);
    }
    return mask;
}

enum {
    DARWIN_SPAWN_DEFAULT_SIGNALS = 4, DARWIN_SPAWN_SIGNAL_MASK = 8,
    DARWIN_SPAWN_SETPGROUP = 0x0002, DARWIN_SPAWN_SETEXEC = 0x0040, DARWIN_SPAWN_CLOEXEC_DEFAULT = 0x4000,
    DARWIN_SPAWN_OPEN = 0, DARWIN_SPAWN_CLOSE = 1, DARWIN_SPAWN_DUP2 = 2, DARWIN_SPAWN_INHERIT = 3,
    DARWIN_SPAWN_CHDIR = 5, DARWIN_SPAWN_FCHDIR = 6,
};

_Static_assert(sizeof(DarwinSpawnFileAction) == 1040 && offsetof(DarwinSpawnFileAction, path) == 14 &&
               offsetof(DarwinSpawnFileAction, directory) == 8, "Darwin spawn file action layout");

static int64_t darwin_coalition(KernelTask *task, const uint64_t args[8]) {
    enum { CREATE = 1, TERMINATE = 2, REAP = 3 };
    const KernelCredentials *cred = kernel_task_cred(task);
    if (kernel_getpid(task) != 1 || cred->euid || !kernel_cred_capable(cred, KERNEL_CAP_SYS_RESOURCE))
        return -LINUX_EPERM;
    KernelProcessTable *table = kernel_cred_table(task->process);
    const GuestMemory *memory = task->process->memory;
    uint64_t id;
    switch (args[0]) {
    case CREATE: {
        if (guest_memory_prefix(memory, (GuestAddress){args[1]}, sizeof(id), GUEST_WRITE) != sizeof(id))
            return -LINUX_EFAULT;
        int error = kernel_ptable_create_coalition(table, task->process->pid, (unsigned)args[2], &id);
        if (!error && (error = guest_copy_out(memory, args[1], &id, sizeof(id)))) {
            kernel_ptable_end_coalition(table, task->process->pid, id, 0);
            kernel_ptable_end_coalition(table, task->process->pid, id, 1);
        }
        return error;
    }
    case TERMINATE: case REAP:
        if (args[2]) return -LINUX_EINVAL;
        if (guest_copy_in(memory, args[1], &id, sizeof(id))) return -LINUX_EFAULT;
        return kernel_ptable_end_coalition(table, task->process->pid, id, args[0] == REAP);
    default: return -LINUX_ENOSYS;
    }
}

static int64_t darwin_coalition_info(KernelTask *task, const uint64_t args[8]) {
    if (args[0] != 2) return -LINUX_ENOSYS; // COALITION_INFO_SET_NAME
    const GuestMemory *memory = task->process->memory;
    uint64_t id, size;
    if (guest_copy_in(memory, args[1], &id, sizeof(id)) || guest_copy_in(memory, args[3], &size, sizeof(size)))
        return -LINUX_EFAULT;
    char name[sizeof(((KernelDarwinCoalition *)0)->name)] = {0};
    if (size >= sizeof(name)) size = sizeof(name) - 1;
    if (size && guest_copy_in(memory, args[2], name, (size_t)size)) return -LINUX_EFAULT;
    return kernel_ptable_name_coalition(kernel_cred_table(task->process), task->process->pid, id, name);
}

static int64_t darwin_coalition_ledger(KernelTask *task, const uint64_t args[8]) {
    if (args[0] != 1) return -LINUX_EINVAL; // COALITION_LEDGER_SET_LOGICAL_WRITES_LIMIT
    const KernelCredentials *cred = kernel_task_cred(task);
    if (cred->euid || !kernel_cred_capable(cred, KERNEL_CAP_SYS_RESOURCE)) return -LINUX_EPERM;
    const GuestMemory *memory = task->process->memory;
    uint64_t id, size;
    int64_t mib;
    if (guest_copy_in(memory, args[1], &id, sizeof(id)) || guest_copy_in(memory, args[3], &size, sizeof(size)))
        return -LINUX_EFAULT;
    if (size != sizeof(mib)) return -LINUX_EINVAL;
    if (guest_copy_in(memory, args[2], &mib, sizeof(mib))) return -LINUX_EFAULT;
    return kernel_ptable_set_coalition_write_limit(kernel_cred_table(task->process), task->process->pid, id, mib);
}

static void darwin_charge_write(KernelTask *task, const DarwinHost *darwin, int fd, uint64_t bytes) {
    KernelProcessTable *table = kernel_cred_table(task->process);
    KernelPidRecord process;
    if (!table || kernel_ptable_get(table, task->process->pid, &process) || !process.darwin_coalitions.id[0])
        return;
    GuestFileDescription *file = guest_fd_acquire((task->process->files ? task->process->files->table : NULL), fd);
    if (!file) return;
    KernelStat status;
    int regular = !kernel_file_stat(file, &status) && (status.mode & 0170000u) == 0100000u;
    guest_file_release(file);
    if (regular) {
        uint64_t id = process.darwin_coalitions.id[0];
        uint64_t threshold = kernel_ptable_charge_coalition_write(table, id, bytes);
        if (threshold && darwin->coalition_write_limit_exceeded) darwin->coalition_write_limit_exceeded(id, threshold);
    }
}

static int darwin_spawn_files(KernelFiles *kernel_files, const DarwinSpawnRequest *request, uint64_t *replaced) {
    GuestFdTable *files = kernel_files->table;
    if (request->flags & DARWIN_SPAWN_CLOEXEC_DEFAULT)
        for (int fd = guest_fd_next(files, 0); fd >= 0; fd = guest_fd_next(files, fd + 1))
            guest_fd_set_flags(files, fd, GUEST_FD_CLOEXEC);
    for (uint32_t i = 0; i < request->file_count; ++i) {
        const DarwinSpawnFileAction *action = &request->files[i];
        int target = -1;
        int error;
        switch (action->type) {
        case DARWIN_SPAWN_OPEN: {
            uint64_t flags;
            error = darwin_open_flags((uint32_t)action->flags_or_target, &flags);
            if (error) return error;
            if (flags & KOPEN_CREAT) return -LINUX_EOPNOTSUPP;
            GuestFileDescription *opened;
            error = kernel_files_open_action(kernel_files, action->path, flags, &opened);
            if (!error) error = guest_fd_install_file(files, action->fd, opened, 0);
            target = action->fd;
            break;
        }
        case DARWIN_SPAWN_CLOSE:
            error = guest_fd_close(files, action->fd);
            target = action->fd;
            break;
        case DARWIN_SPAWN_DUP2:
            error = action->fd == action->flags_or_target ? guest_fd_set_flags(files, action->fd, 0) :
                    guest_fd_dup_exact(files, action->fd, action->flags_or_target, 0);
            if (action->fd != action->flags_or_target) target = action->flags_or_target;
            break;
        case DARWIN_SPAWN_INHERIT:
            error = guest_fd_set_flags(files, action->fd, 0);
            break;
        case DARWIN_SPAWN_CHDIR:
            error = kernel_files_chdir(kernel_files, action->directory);
            break;
        case DARWIN_SPAWN_FCHDIR:
            error = kernel_files_fchdir(kernel_files, action->fd);
            break;
        default: return -LINUX_EOPNOTSUPP;
        }
        if (error < 0) return error;
        if (replaced && target >= 0) replaced[target / 64] |= UINT64_C(1) << (target % 64);
    }
    return 0;
}

int kernel_darwin_spawn_apply(KernelTask *task, const DarwinSpawnRequest *request) {
    KernelProcessTable *table = kernel_cred_table(task->process);
    if (request->disclaim_responsibility && !table) return -LINUX_EOPNOTSUPP;
    if (request->coalitions.id[0] || request->coalitions.id[1]) {
        int error = kernel_ptable_join_spawn_coalitions(table, task->process->pid, &request->coalitions);
        if (error) return error;
    }
    int error = 0;
    if (request->file_count || (request->flags & DARWIN_SPAWN_CLOEXEC_DEFAULT)) {
        if (request->set_exec) {
            GuestFdTable *staged = calloc(1, sizeof(*staged));
            if (!staged) return -LINUX_ENOMEM;
            guest_fd_table_copy((task->process->files ? task->process->files->table : NULL), staged);
            // SETEXEC runs in the caller. A later failed action must not
            // leave it in a different directory or with altered descriptors.
            KernelFiles *current = task->process->files;
            int change_dir = 0;
            for (uint32_t i = 0; i < request->file_count; ++i)
                if (request->files[i].type == DARWIN_SPAWN_CHDIR || request->files[i].type == DARWIN_SPAWN_FCHDIR)
                    change_dir = 1;
            KernelFiles files = {0};
            error = kernel_files_inherit(current, &files, staged, !change_dir);
            uint64_t replaced[GUEST_FD_BITMAP_WORDS] = {0};
            if (!error) error = darwin_spawn_files(&files, request, replaced);
            if (!error && !current) error = -LINUX_EBADF; // no table to commit the actions to
            if (error) guest_fd_table_close_all(staged);
            else {
                guest_fd_table_commit_copy(current->table, staged, replaced);
                if (change_dir) {
                    KernelFsContext *old = current->fs;
                    current->fs = files.fs;
                    files.fs = old;
                }
            }
            kernel_files_release(&files);
            free(staged);
        } else {
            error = darwin_spawn_files(task->process->files, request, NULL);
        }
    }
    if (error) return error;
    if (request->disclaim_responsibility) kernel_ptable_darwin_responsibility_on_exec(table, task->process->pid, 1);
    if (request->set_bootstrap) task->process->darwin.bootstrap = request->bootstrap;
    if (request->set_registered) {
        DarwinAbiState *dstate = &task->process->darwin;
        for (size_t i = 0; i < 3; ++i) {
            uint32_t prev = dstate->registered_ports[i];
            dstate->registered_ports[i] = 0;
            if (prev) {
                DarwinPort *p = darwin_port(dstate, prev);
                if (p) darwin_mach_forget_unreferenced(dstate, p);
            }
        }
        for (size_t i = 0; i < request->registered_count && i < 3; ++i) {
            if (request->registered_channels[i])
                dstate->registered_ports[i] = darwin_mach_import(dstate, request->registered_channels[i], 0);
        }
    }
    if (request->flags & DARWIN_SPAWN_DEFAULT_SIGNALS)
        kernel_signal_default_mask(task, kernel_darwin_signal_mask(request->default_signals, 0));
    if (request->flags & DARWIN_SPAWN_SIGNAL_MASK)
        kernel_signal_swap_mask(task, kernel_darwin_signal_mask(request->signal_mask, 0));
    if (request->flags & DARWIN_SPAWN_SETPGROUP) {
        GuestSyscall pg = {.number = 154, .args = {0, (uint64_t)(int64_t)request->pgroup}};
        kernel_darwin_linux_syscall(task, &pg);
    }
    if (request->audit_session >= 100000) {
        DarwinAuditInfo info = darwin_audit_info(task);
        info.session = request->audit_session;
        darwin_audit_sync_initial_flag(&info);
        task->process->darwin_audit = info;
    }
    if (request->flags & 0x0400 /* POSIX_SPAWN_SETSID */) {
        GuestSyscall sid = {.number = 157};
        kernel_darwin_linux_syscall(task, &sid);
    }
    if (request->set_login && table) {
        char login[KERNEL_DARWIN_LOGIN_BYTES] = {0};
        memcpy(login, request->login, sizeof(login));
        login[sizeof(login) - 1] = '\0';
        (void)kernel_ptable_darwin_login(table, task->process->pid, login, 1);
    }
    if (request->set_groups || request->set_gid || request->set_uid) {
        KernelCredentials cred = *kernel_task_cred(task);
        uint32_t root = kernel_cred_canonical_id(task, KERNEL_UID_MAP, 0);
        if (request->set_groups) {
            uint32_t mapped[16];
            size_t count = request->ngroups <= 16 ? request->ngroups : 16;
            for (size_t i = 0; i < count; ++i) {
                mapped[i] = kernel_cred_canonical_id(task, KERNEL_GID_MAP, request->groups[i]);
                if (mapped[i] == UINT32_MAX) return -LINUX_EINVAL;
            }
            error = kernel_cred_setgroups(&cred, mapped, count);
            if (error) return error;
        }
        if (request->set_gid) {
            uint32_t g = kernel_cred_canonical_id(task, KERNEL_GID_MAP, request->gid);
            if (g == UINT32_MAX) return -LINUX_EINVAL;
            error = kernel_cred_setresgid(&cred, g, g, g);
            if (error) return error;
        }
        if (request->set_uid) {
            uint32_t u = kernel_cred_canonical_id(task, KERNEL_UID_MAP, request->uid);
            if (u == UINT32_MAX) return -LINUX_EINVAL;
            error = kernel_cred_setresuid(&cred, u, u, u, root);
            if (error) return error;
        }
        kernel_cred_commit(task, &cred);
    }
    return 0;
}

static int darwin_spawn_ports(KernelTask *task, uint64_t address, uint64_t size, DarwinSpawnRequest *request,
                              uint32_t names[DARWIN_SPAWN_PORT_ACTION_MAX], uint32_t *count) {
    const GuestMemory *memory = task->process->memory;
    DarwinSpawnPortActions header;
    if (size < sizeof(header)) return -LINUX_EINVAL;
    if (guest_copy_in(memory, address, &header, sizeof(header))) return -LINUX_EFAULT;
    if (header.count > header.allocated || header.count > DARWIN_SPAWN_PORT_ACTION_MAX ||
        size != sizeof(header) + (uint64_t)header.count * sizeof(DarwinSpawnPortAction)) return -LINUX_EINVAL;

    DarwinSpawnPortAction actions[DARWIN_SPAWN_PORT_ACTION_MAX];
    if (header.count && guest_copy_in(memory, address + sizeof(header), actions, header.count * sizeof(actions[0])))
        return -LINUX_EFAULT;
    DarwinAbiState *state = &task->process->darwin;
    for (uint32_t i = 0; i < header.count; ++i) {
        const DarwinSpawnPortAction *action = &actions[i];
        uint32_t name = action->name;
        DarwinPort *port = darwin_port(state, name);
        if (action->type == DARWIN_SPAWN_SPECIAL_PORT) {
            if (action->which == DARWIN_TASK_BOOTSTRAP_PORT) {
                if (request->set_exec && port && port->kind == DARWIN_PORT_RECEIVE) return -LINUX_EOPNOTSUPP;
                int error = darwin_resolve_bootstrap(task, name, &request->bootstrap);
                if (error) return error == DARWIN_KERN_NOT_SUPPORTED ? -LINUX_EOPNOTSUPP : -LINUX_EINVAL;
                request->set_bootstrap = 1;
            }
            continue;
        }
        if (action->type == DARWIN_SPAWN_REGISTERED_PORTS) {
            if (request->registered_count >= 3) return -LINUX_EINVAL;
            if (request->set_exec && port && port->kind == DARWIN_PORT_RECEIVE) return -LINUX_EOPNOTSUPP;
            uint32_t channel = 0;
            int error = darwin_resolve_special_channel(task, name, &channel);
            if (error) return error == DARWIN_KERN_NOT_SUPPORTED ? -LINUX_EOPNOTSUPP : -LINUX_EINVAL;
            request->registered_channels[request->registered_count++] = channel;
            request->set_registered = 1;
            continue;
        }
        if (action->type == 1 /* PSPA_EXCEPTION */) {
            continue;
        }
        if (action->type == DARWIN_SPAWN_AU_SESSION) {
            if (name == DARWIN_AUDIT_SESSION && state->audit_refs) {
                request->audit_session = darwin_audit_info(task).session;
                continue;
            }
            if (port && port->kind == DARWIN_PORT_AUDIT_SESSION && port->send_refs) {
                request->audit_session = port->watch_pid;
                continue;
            }
            return -LINUX_EINVAL;
        }
        if (action->type != DARWIN_SPAWN_WATCHPORT || request->set_exec) return -LINUX_EOPNOTSUPP;
        if (!name || name == UINT32_MAX) continue; // MACH_PORT_NULL or MACH_PORT_DEAD
        uint32_t *system = darwin_system_send_refs(state, name);
        if (!((port && port->send_refs) || (system && *system))) return -LINUX_EINVAL;
        if (!port || port->kind != DARWIN_PORT_RECEIVE) return -LINUX_EOPNOTSUPP;
        names[(*count)++] = name;
    }
    return 0;
}

static void darwin_spawn_attach_watchports(KernelTask *task, int32_t child, const uint32_t *names, uint32_t count) {
    KernelProcessTable *table = kernel_cred_table(task->process);
    if (!count || !table) return;
    int32_t pid = kernel_ptable_pid_resolve(table, task->process->pid, child);
    KernelPidRecord record;
    if (!pid || kernel_ptable_get(table, pid, &record) || record.state == KERNEL_PID_ZOMBIE ||
        record.kind != KERNEL_PID_PROCESS || record.parent != task->process->pid) return;
    DarwinAbiState *state = &task->process->darwin;
    kernel_darwin_abi_lock(task->process);
    for (uint32_t i = 0; i < count; ++i) {
        DarwinPort *port = kernel_darwin_receive_port(state, names[i]);
        if (port) {
            port->watch_pid = pid;
            port->watch_identity = record.identity;
        }
    }
    kernel_darwin_abi_unlock(task->process);
}

static int darwin_spawn_mac(const GuestMemory *memory, uint64_t address, uint64_t size, DarwinSpawnRequest *request) {
    struct { uint32_t allocated, count; } header;
    if (size < sizeof(header)) return -LINUX_EINVAL;
    if (guest_copy_in(memory, address, &header, sizeof(header))) return -LINUX_EFAULT;
    if (header.count > header.allocated ||
        size != sizeof(header) + (uint64_t)header.count * sizeof(DarwinSpawnMacExtension)) return -LINUX_EINVAL;
    if (!header.count) return 0;
    if (header.count != 1) return -LINUX_EOPNOTSUPP;
    DarwinSpawnMacExtension extension;
    if (guest_copy_in(memory, address + sizeof(header), &extension, sizeof(extension))) return -LINUX_EFAULT;
    if (strncmp(extension.policy, "Quarantine", sizeof(extension.policy)) ||
        extension.size != sizeof(DarwinSpawnResponsibility)) return -LINUX_EOPNOTSUPP;
    // libquarantine's responsibility_spawnattrs_setdisclaim emits this record.
    // Only the self-attribution request is handled here.
    DarwinSpawnResponsibility policy;
    if (guest_copy_in(memory, extension.data, &policy, sizeof(policy))) return -LINUX_EFAULT;
    if (policy.version != 1 || policy.size != sizeof(policy) || policy.disclaim > 1 ||
        policy.reserved[0] || policy.reserved[1] || policy.reserved[2]) return -LINUX_EOPNOTSUPP;
    request->disclaim_responsibility = policy.disclaim;
    return 0;
}

typedef struct {
    KernelTask *task;
    const char *label;
    DarwinVaultLabel pending;
} DarwinStorageRequest;

static int darwin_check_storage_scope(void *context, const char *path, const char *mount_path,
                                      const KernelStat *status) {
    DarwinStorageRequest *request = context;
    KernelTask *task = request->task;
    const char *relative = kernel_path_below(path, "/private/var/folders");
    if (!relative || !*relative) return -LINUX_EPERM;
    if (kernel_cred_guest_id(task, KERNEL_UID_MAP, kernel_task_cred(task)->euid) != 0) {
        if (!darwin_user_vault(task, path, status, request->label)) return -LINUX_EPERM;
        size_t path_len = strlen(path);
        if (path_len >= sizeof(request->pending.root_path)) return -LINUX_ENAMETOOLONG;
        request->pending = (DarwinVaultLabel){.dev = status->dev, .ino = status->ino, .owner = status->uid};
        strcpy(request->pending.name, request->label);
        memcpy(request->pending.root_path, path, path_len + 1);
    }
    const KernelProcess *process = task->process;
    const DarwinSandboxFile file = {.path = path, .mount_path = mount_path, .mode = 0040000};
    int access = kernel_ptable_darwin_sandbox_file(kernel_cred_table(process), process->pid,
                                                  KERNEL_DARWIN_SANDBOX_WRITE_XATTR, &file);
    return access > 0 ? -LINUX_EPERM : access;
}

static void darwin_hex_encode(const uint8_t *bytes, size_t nbytes, char *out) {
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < nbytes; ++i) {
        out[i * 2] = digits[bytes[i] >> 4];
        out[i * 2 + 1] = digits[bytes[i] & 15];
    }
    out[nbytes * 2] = 0;
}

static int darwin_canonicalize_extension_path(KernelFiles *files, const char *path, int follow,
                                              int prefix_match, char out[DARWIN_PATH_MAX],
                                              const char **mount_path) {
    *mount_path = NULL;
    if (!files) {
        size_t len = strlen(path);
        if (len >= DARWIN_PATH_MAX) return -LINUX_ENAMETOOLONG;
        memcpy(out, path, len + 1);
        return 0;
    }
    KernelPath resolved;
    int error = kernel_path_resolve(files, KERNEL_AT_FDCWD, path,
                                    follow ? KERNEL_PATH_FOLLOW : 0, &resolved);
    if (!error) {
        error = kernel_path_guest_name(&resolved, out, DARWIN_PATH_MAX);
        if (!error) *mount_path = kernel_mount_relative_path(resolved.mount, out);
        kernel_path_release(&resolved);
        return error;
    }
    if (!prefix_match || error != -LINUX_ENOENT) return error;
    // SANDBOX_EXTENSION_PREFIXMATCH allows issuing an extension for a path whose leaf
    // does not yet exist; resolve the longest existing ancestor so symlinks like /var -> /private/var
    // match canonicalized sandbox rules.
    char prefix[DARWIN_PATH_MAX];
    size_t len = strlen(path);
    if (len >= sizeof(prefix)) return -LINUX_ENAMETOOLONG;
    memcpy(prefix, path, len + 1);
    while (len > 1 && prefix[len - 1] == '/') prefix[--len] = 0;
    size_t cut = len;
    while (cut > 0) {
        while (cut > 0 && prefix[cut - 1] != '/') --cut;
        size_t ancestor_len = cut > 1 ? cut - 1 : 1;
        char saved = prefix[ancestor_len];
        prefix[ancestor_len] = 0;
        error = kernel_path_resolve(files, KERNEL_AT_FDCWD, prefix, KERNEL_PATH_FOLLOW, &resolved);
        prefix[ancestor_len] = saved;
        if (!error) {
            char base[DARWIN_PATH_MAX];
            error = kernel_path_guest_name(&resolved, base, sizeof(base));
            const KernelMount *mount = resolved.mount;
            kernel_path_release(&resolved);
            if (error) return error;
            const char *suffix = path + (cut > 1 ? cut - 1 : 0);
            size_t base_len = strlen(base), suffix_len = strlen(suffix);
            if (base_len == 1 && base[0] == '/' && suffix[0] == '/') base_len = 0;
            if (base_len + suffix_len >= DARWIN_PATH_MAX) return -LINUX_ENAMETOOLONG;
            memcpy(out, base, base_len);
            memcpy(out + base_len, suffix, suffix_len + 1);
            *mount_path = kernel_mount_relative_path(mount, out);
            return 0;
        }
        if (error != -LINUX_ENOENT) return error;
        if (cut <= 1) break;
        --cut;
    }
    return -LINUX_ENOENT;
}

// Handles container extensions (25A362) and app-sandbox file extensions issued by system agents.
static int darwin_container_extension(KernelTask *task, const DarwinHost *darwin, unsigned op, uint64_t address) {
    const GuestMemory *memory = task->process->memory;
    KernelProcessTable *table = kernel_cred_table(task->process);
    int32_t pid = task->process->pid;
    char token[KERNEL_DARWIN_CONTAINER_TOKEN];
    if (op == DARWIN_SANDBOX_EXTENSION_RELEASE) {
        struct { uint64_t handle, reserved[2]; } request;
        if (guest_copy_in(memory, address, &request, sizeof(request))) return -LINUX_EFAULT;
        if (request.reserved[0] || request.reserved[1]) return -LINUX_ENOSYS;
        int result = kernel_ptable_release_darwin_container(table, pid, request.handle);
        if (result == -LINUX_EINVAL) result = kernel_ptable_release_darwin_extension(table, pid, request.handle);
        return result;
    }
    if (!darwin->entropy) return -LINUX_ENOSYS;
    if (op == DARWIN_SANDBOX_EXTENSION_CONSUME) {
        struct { uint64_t text, length, output; } request;
        if (guest_copy_in(memory, address, &request, sizeof(request))) return -LINUX_EFAULT;
        char ext[KERNEL_DARWIN_FILE_EXTENSION_TOKEN];
        int is_container = request.length == sizeof(token);
        if (!is_container && request.length != sizeof(ext)) {
            if (darwin->diag_log) darwin->diag_log("sandbox_ext_consume_len", request.length, pid, 0);
            return -LINUX_ENOSYS;
        }
        if (is_container) {
            if (guest_copy_in(memory, request.text, token, sizeof(token))) return -LINUX_EFAULT;
            if (token[sizeof(token) - 1]) return -LINUX_EINVAL;
        } else {
            if (guest_copy_in(memory, request.text, ext, sizeof(ext))) return -LINUX_EFAULT;
            if (ext[sizeof(ext) - 1]) return -LINUX_EINVAL;
        }
        uint64_t handle;
        // Check output before consuming. A rejected token must leave the result untouched.
        if (guest_memory_prefix(memory, (GuestAddress){request.output}, sizeof(handle), GUEST_WRITE) != sizeof(handle))
            return -LINUX_EFAULT;
        darwin->entropy(&handle, sizeof(handle));
        handle = (handle & INT64_MAX) | 1;
        int result = is_container ? kernel_ptable_consume_darwin_container(table, pid, token, handle)
                                  : kernel_ptable_consume_darwin_extension(table, pid, ext, handle);
        if (result) return result;
        return guest_copy_out(memory, request.output, &handle, sizeof(handle));
    }
    struct { uint64_t name, kind, path, flags, output, pid, version; } request;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return -LINUX_EFAULT;
    char name[128], path[DARWIN_PATH_MAX];
    int error = guest_copy_string(memory, request.name, name, sizeof(name));
    if (error) return error;
    if (!strcmp(name, "com.apple.sandbox.container")) {
        if (request.kind || (request.flags & ~0x3c076u)) return -LINUX_ENOSYS;
        if (!request.pid || request.pid > INT32_MAX || !request.version || request.version > INT32_MAX)
            return -LINUX_EINVAL;
        if (!darwin_has_entitlement(task, "com.apple.private.security.appcontainer-authority")) return -LINUX_EPERM;
        error = guest_copy_string(memory, request.path, path, sizeof(path));
        if (error) return error;
        char canonical[DARWIN_PATH_MAX];
        const char *mount_path = NULL;
        int follow = (request.flags & 0x0020u) == 0; // SANDBOX_EXTENSION_NOFOLLOW
        error = darwin_canonicalize_extension_path(task->process->files, path, follow, 0, canonical, &mount_path);
        if (error) return error;
        if (guest_memory_prefix(memory, (GuestAddress){request.output}, sizeof(token), GUEST_WRITE) != sizeof(token))
            return -LINUX_EFAULT;
        uint8_t bytes[(sizeof(token) - 1) / 2];
        darwin->entropy(bytes, sizeof(bytes));
        darwin_hex_encode(bytes, sizeof(bytes), token);
        error = kernel_ptable_issue_darwin_container(table, pid, (int32_t)request.pid, (uint32_t)request.version, canonical, token);
        if (!error) return guest_copy_out(memory, request.output, token, sizeof(token));
        if (error != -LINUX_ENOENT) return error;
        // Unregistered container classes (e.g. DaemonData in /Library/Daemon Containers/<UUID>/Data)
        // are issued by containermanagerd as scoped read-write file extensions.
        char ext[KERNEL_DARWIN_FILE_EXTENSION_TOKEN];
        if (guest_memory_prefix(memory, (GuestAddress){request.output}, sizeof(ext), GUEST_WRITE) != sizeof(ext))
            return -LINUX_EFAULT;
        uint8_t ext_bytes[(sizeof(ext) - 1) / 2];
        darwin->entropy(ext_bytes, sizeof(ext_bytes));
        darwin_hex_encode(ext_bytes, sizeof(ext_bytes), ext);
        error = kernel_ptable_issue_darwin_extension(table, pid, (int32_t)request.pid, (uint32_t)request.version, canonical, 1, ext);
        if (error) return error;
        return guest_copy_out(memory, request.output, ext, sizeof(ext));
    }
    // Accept macOS SANDBOX_EXTENSION_{CANONICAL,PREFIXMATCH,NO_REPORT,NOFOLLOW,NO_STORAGE_CLASS,USER_INTENT,MACL_LEARNING}
    // plus internal target flags (_to_self 0x10000, _to_process 0x20000) for file extension classes.
    if (request.kind || (request.flags & ~0x3c076u)) {
        if (darwin->diag_log) darwin->diag_log("sbx_ext_flags", request.flags, request.kind, 0);
        return -LINUX_ENOSYS;
    }
    if (((request.flags & 0x10000u) && (!request.pid || request.pid > INT32_MAX)) ||
        ((request.flags & 0x20000u) && (!request.version || request.version > INT32_MAX)))
        return -LINUX_EINVAL;
    error = guest_copy_string(memory, request.path, path, sizeof(path));
    if (error) return error;
    if (*path != '/') return -LINUX_EINVAL;
    char canonical[DARWIN_PATH_MAX];
    const char *mount_path = NULL;
    int follow = (request.flags & 0x0020u) == 0;       // SANDBOX_EXTENSION_NOFOLLOW
    int prefix_match = (request.flags & 0x0004u) != 0; // SANDBOX_EXTENSION_PREFIXMATCH
    error = darwin_canonicalize_extension_path(task->process->files, path, follow, prefix_match, canonical, &mount_path);
    if (error) return error;
    int read_only = !strcmp(name, "com.apple.app-sandbox.read");
    int writable = !strcmp(name, "com.apple.app-sandbox.read-write");
    int is_app_group = !strcmp(name, "com.apple.sandbox.application-group");
    if (!(is_app_group && darwin_has_entitlement(task, "com.apple.private.security.appcontainer-authority"))) {
        const DarwinSandboxFile file = {.path = canonical, .mount_path = mount_path, .mode = 0040000};
        unsigned sbx_op = writable ? KERNEL_DARWIN_SANDBOX_WRITE_DATA : KERNEL_DARWIN_SANDBOX_READ_DATA;
        int access = kernel_ptable_darwin_sandbox_file(table, pid, sbx_op, &file);
        if (access) return access < 0 ? access : -LINUX_EPERM;
    }
    char ext[KERNEL_DARWIN_FILE_EXTENSION_TOKEN];
    if (guest_memory_prefix(memory, (GuestAddress){request.output}, sizeof(ext), GUEST_WRITE) != sizeof(ext))
        return -LINUX_EFAULT;
    uint8_t bytes[(sizeof(ext) - 1) / 2];
    darwin->entropy(bytes, sizeof(bytes));
    darwin_hex_encode(bytes, sizeof(bytes), ext);
    int32_t target_pid = (request.flags & (0x10000u | 0x20000u)) ? (int32_t)request.pid : 0;
    uint32_t target_version = (request.flags & 0x20000u) ? (uint32_t)request.version : 0;
    error = kernel_ptable_issue_darwin_extension(table, pid, target_pid, target_version, canonical, !read_only, ext);
    if (error) return error;
    return guest_copy_out(memory, request.output, ext, sizeof(ext));
}

static int darwin_register_app_container(KernelTask *task, uint64_t address) {
    // libsystem_sandbox on 25A362 supplies one sign-extended descriptor.
    uint64_t fd;
    if (guest_copy_in(task->process->memory, address, &fd, sizeof(fd))) return -LINUX_EFAULT;
    if (fd > INT32_MAX) return -LINUX_EBADF;
    if (!darwin_has_entitlement(task, "com.apple.private.security.appcontainer-authority")) return -LINUX_EPERM;
    KernelStat status;
    char path[DARWIN_PATH_MAX];
    int error = kernel_files_directory_info(task->process->files, (int)fd, path, sizeof(path), &status);
    if (error) return error;
    uint32_t euid = kernel_task_cred(task)->euid;
    if (status.uid != euid && euid != 0) return -LINUX_EPERM;
    return kernel_ptable_register_darwin_container(kernel_cred_table(task->process), task->process->pid,
                                                   status.uid, path);
}

static int darwin_check_app_container(KernelTask *task, uint64_t address) {
    struct { uint64_t fd, out_ptr, reserved; } req;
    if (guest_copy_in(task->process->memory, address, &req, sizeof(req))) return -LINUX_EFAULT;
    if (req.fd > INT32_MAX) return -LINUX_EBADF;
    if (!req.out_ptr) return -LINUX_EINVAL;
    KernelStat status;
    char path[DARWIN_PATH_MAX];
    int error = kernel_files_directory_info(task->process->files, (int)req.fd, path, sizeof(path), &status);
    if (error) return error;
    uint8_t flags = kernel_ptable_darwin_container_registered(kernel_cred_table(task->process), path) ? 1u : 0u;
    return guest_copy_out(task->process->memory, req.out_ptr, &flags, sizeof(flags)) ? -LINUX_EFAULT : 0;
}

static int darwin_rootless_storage(KernelTask *task, uint64_t address) {
    const GuestMemory *memory = task->process->memory;
    struct { uint64_t fd, label; } request;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return -LINUX_EFAULT;
    if (request.fd > INT32_MAX) return -LINUX_EBADF;
    char label[DARWIN_SANDBOX_STORAGE_LABEL_SIZE];
    int error = guest_copy_string(memory, request.label, label, sizeof(label));
    if (error) return error;
    uint32_t kind = 0;
    if (!strcmp(label, "folders")) {
        if (kernel_cred_guest_id(task, KERNEL_UID_MAP, kernel_task_cred(task)->euid) != 0 ||
            !task->process->darwin.storage_folders) return -LINUX_EPERM;
        kind = KERNEL_STORAGE_LABEL_FOLDERS;
    } else if (*label) {
        if (strchr(label, '/')) return -LINUX_EINVAL;
        kind = KERNEL_STORAGE_LABEL_DATAVAULT;
    } else {
        return -LINUX_EOPNOTSUPP;
    }
    DarwinStorageRequest scope = {.task = task, .label = label};
    error = kernel_files_set_dir_attribute(task->process->files, (int)request.fd, KERNEL_DIR_STORAGE_LABEL, kind,
                                           label, darwin_check_storage_scope, &scope);
    if (!error) task->process->darwin.pending_vault = scope.pending;
    return error;
}

static int darwin_sandbox_apply(KernelTask *task, const DarwinHost *darwin, uint64_t address) {
    const GuestMemory *memory = task->process->memory;
    DarwinSandboxApply request;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return -LINUX_EFAULT;
    if (!request.size || request.size > DARWIN_SANDBOX_PROFILE_MAX) {
        if (darwin && darwin->diag_log) darwin->diag_log("sandbox_apply_size", request.size, 0, 0);
        return -LINUX_EINVAL;
    }
    if (!!request.container != !!request.container_size || request.container_size > DARWIN_PATH_MAX) {
        if (darwin && darwin->diag_log)
            darwin->diag_log("sandbox_apply_cont", request.container, request.container_size, 0);
        return -LINUX_EINVAL;
    }
    if (request.container) {
        char container_path[DARWIN_PATH_MAX];
        if (guest_copy_in(memory, request.container, container_path, (size_t)request.container_size))
            return -LINUX_EFAULT;
    }
    KernelProcessTable *table = kernel_cred_table(task->process);
    if (request.size > DARWIN_SANDBOX_PROFILE_MAX) {
        if (table && (table->records->flags & KERNEL_PID_TABLE_DARWIN_UNSANDBOXED))
            return kernel_ptable_install_darwin_sandbox(table, task->process->pid, NULL, (size_t)request.size);
        if (darwin && darwin->diag_log)
            darwin->diag_log("sandbox_apply_e2big", request.size, task->process->pid, 0);
        return -LINUX_E2BIG;
    }
    uint8_t *bytes = malloc((size_t)request.size);
    if (!bytes) return -LINUX_ENOMEM;
    int result = guest_copy_in(memory, request.bytecode, bytes, (size_t)request.size);
    if (!result)
        result = kernel_ptable_install_darwin_sandbox(table, task->process->pid,
                                                     bytes, (size_t)request.size);
    if (result < 0 && darwin && darwin->diag_log) {
        darwin->diag_log("sandbox_apply_err", request.size, result,
                         table ? (int64_t)table->records->flags : -1);
        if (result == -LINUX_EOPNOTSUPP) {
            DarwinSandboxProfile p;
            int d = darwin_sandbox_profile_decode(bytes, (size_t)request.size, &p);
            if (d < 0) {
                darwin->diag_log("sandbox_decode_err", d, bytes[0] | ((int64_t)bytes[1] << 8),
                                 (int64_t)bytes[6] | ((int64_t)bytes[7] << 8) | ((int64_t)bytes[8] << 16));
            } else {
                uint32_t bop = 0, bflt = 0, barg = 0;
                (void)darwin_sandbox_check_guest_profile_diag(&p, DARWIN_SANDBOX_MACOS_25A362, &bop, &bflt, &barg);
                darwin->diag_log("sandbox_why", bop, bflt, barg);
            }
        }
    }
    free(bytes);
    return result;
}

static int darwin_sandbox_builtin(KernelTask *task, const DarwinHost *darwin, uint64_t address, int install) {
    KernelProcessTable *table = kernel_cred_table(task->process);
    if (!darwin->sandbox_builtin || !table || table->records->darwin_sandbox_schema != DARWIN_SANDBOX_MACOS_25A362)
        return install ? -LINUX_EINVAL : -LINUX_ENOENT;
    struct { uint64_t name, container, container_size; } request = {0};
    const GuestMemory *memory = task->process->memory;
    size_t size = install ? sizeof(request) : sizeof(request.name);
    if (guest_copy_in(memory, address, &request, size)) return -LINUX_EFAULT;
    if (!!request.container != !!request.container_size || request.container_size > DARWIN_PATH_MAX)
        return -LINUX_EINVAL;
    if (request.container) {
        char container_path[DARWIN_PATH_MAX];
        if (guest_copy_in(memory, request.container, container_path, (size_t)request.container_size))
            return -LINUX_EFAULT;
    }
    char name[128];
    int result = guest_copy_string(memory, request.name, name, sizeof(name));
    if (result) return result;
    if (!install) return darwin->sandbox_builtin(name, NULL, NULL);
    size = DARWIN_SANDBOX_PROFILE_MAX;
    uint8_t *bytes = malloc(size);
    if (!bytes) return -LINUX_ENOMEM;
    result = darwin->sandbox_builtin(name, bytes, &size);
    if (!result) result = kernel_ptable_install_darwin_sandbox(table, task->process->pid, bytes, size);
    free(bytes);
    return result == -LINUX_ENOENT ? -LINUX_EINVAL : result;
}

static int darwin_sysv_ipc(KernelTask *task, enum KernelDarwinSandboxSysVOp kind) {
    KernelProcess *process = task->process;
    int denied = kernel_ptable_darwin_sandbox_sysv(kernel_cred_table(process), process->pid, kind);
    if (denied) return denied < 0 ? denied : -LINUX_EPERM;
    // The existing IPC backend decodes Linux records. BSD callers still
    // need argument and result translation for the allowed operations.
    return -LINUX_ENOSYS;
}

typedef struct DarwinSandboxReference {
    struct DarwinSandboxReference *next;
    uint64_t handle;
    int32_t pid, version;
    int platform;
    uint8_t *bytes;
    size_t size;
} DarwinSandboxReference;

// distnoted treats a negative reference as permission to omit the check.
// Reserve a usable handle whose decision stays restrictive when we cannot retain a subject.
#define DARWIN_SANDBOX_DENIED_REFERENCE ((uint64_t)INT64_MAX)

static int darwin_sandbox_reference_authorized(KernelTask *task) {
    static const char entitlement[] = "com.apple.private.security.sandbox-reference";
    return darwin_has_entitlement(task, entitlement);
}

static DarwinSandboxReference **darwin_sandbox_reference_slot(DarwinAbiState *state, uint64_t handle) {
    DarwinSandboxReference **slot = &state->sandbox_references;
    while (*slot && (*slot)->handle != handle) slot = &(*slot)->next;
    return slot;
}

static void darwin_sandbox_references_clear(DarwinAbiState *state) {
    while (state->sandbox_references) {
        DarwinSandboxReference *reference = state->sandbox_references;
        state->sandbox_references = reference->next;
        free(reference->bytes);
        free(reference);
    }
    state->sandbox_reference_count = 0;
}

static int darwin_sandbox_reference_retain(KernelTask *task, uint64_t address) {
    if (!darwin_sandbox_reference_authorized(task)) return -LINUX_EPERM;
    const GuestMemory *memory = task->process->memory;
    struct { uint64_t pid, version, output; } request;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return -LINUX_EFAULT;
    DarwinAbiState *state = &task->process->darwin;
    uint64_t handle = DARWIN_SANDBOX_DENIED_REFERENCE;
    DarwinSandboxReference *reference = NULL;
    if (request.pid && request.pid <= INT32_MAX && request.version && request.version <= INT32_MAX &&
        state->sandbox_reference_count < KERNEL_PID_SLOTS && state->last_sandbox_reference < handle - 1) {
        KernelProcessTable *table = kernel_cred_table(task->process);
        size_t size = 0;
        int platform = 0;
        if (!kernel_ptable_capture_darwin_sandbox(table, task->process->pid,
                (int32_t)request.pid, (uint32_t)request.version, NULL, 0, &size, &platform)) {
            reference = calloc(1, sizeof(*reference));
            if (reference) {
                reference->platform = platform;
                reference->size = size;
                if (size) {
                    reference->bytes = malloc(size);
                    if (!reference->bytes || kernel_ptable_capture_darwin_sandbox(table, task->process->pid,
                            (int32_t)request.pid, (uint32_t)request.version, reference->bytes, size, &size,
                            &reference->platform)) {
                        free(reference->bytes);
                        free(reference);
                        reference = NULL;
                    } else {
                        reference->size = size;
                    }
                }
            }
        }
        if (reference) handle = ++state->last_sandbox_reference;
    }
    int result = guest_copy_out(memory, request.output, &handle, sizeof(handle));
    if (result || !reference) {
        if (reference) free(reference->bytes);
        free(reference);
        return result;
    }
    reference->handle = handle;
    reference->pid = (int32_t)request.pid;
    reference->version = (int32_t)request.version;
    reference->next = state->sandbox_references;
    state->sandbox_references = reference;
    ++state->sandbox_reference_count;
    return 0;
}

static int darwin_sandbox_reference_release(KernelTask *task, uint64_t address) {
    if (!darwin_sandbox_reference_authorized(task)) return -LINUX_EPERM;
    uint64_t handle;
    if (guest_copy_in(task->process->memory, address, &handle, sizeof(handle))) return -LINUX_EFAULT;
    if (handle == DARWIN_SANDBOX_DENIED_REFERENCE) return 0;
    DarwinAbiState *state = &task->process->darwin;
    DarwinSandboxReference **slot = darwin_sandbox_reference_slot(state, handle);
    if (!*slot) return -LINUX_ESRCH;
    DarwinSandboxReference *reference = *slot;
    *slot = reference->next;
    free(reference->bytes);
    free(reference);
    --state->sandbox_reference_count;
    return 0;
}

static int darwin_sandbox_reference_check(KernelTask *task, uint64_t handle, unsigned operation,
                                           unsigned filter, const char *argument, const char *mount_path) {
    if (!darwin_sandbox_reference_authorized(task)) return -LINUX_EPERM;
    if (handle == DARWIN_SANDBOX_DENIED_REFERENCE) return 1;
    const DarwinSandboxReference *reference = *darwin_sandbox_reference_slot(&task->process->darwin, handle);
    if (!reference) return -LINUX_ESRCH;
    int result = darwin_sandbox_query_decision(reference->bytes, reference->size,
        reference->platform ? DARWIN_SANDBOX_PLATFORM : DARWIN_SANDBOX_PLATFORM_UNKNOWN, operation, filter,
        argument, mount_path);
    if (result) return result;
    // The same sender can install a policy after connecting. A retained allowance must
    // respect its new policy and cannot authorize a different or unavailable process.
    result = kernel_ptable_check_darwin_sandbox(kernel_cred_table(task->process), task->process->pid,
        reference->pid, reference->version, operation, filter, argument, mount_path);
    return result < 0 ? 1 : result;
}

static int darwin_sandbox_check(KernelTask *task, uint64_t address) {
    const GuestMemory *memory = task->process->memory;
    DarwinSandboxQuery request;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return -LINUX_EFAULT;
    int by_reference = (request.flags & DARWIN_SANDBOX_CHECK_REFERENCE) != 0;
    if (!by_reference && (!request.pid || request.pid > INT32_MAX || request.pid_version > INT32_MAX))
        return -LINUX_ESRCH;
    unsigned operation = 0;
    char argument[DARWIN_PATH_MAX] = "";
    const char *mount_path = NULL;
    if (request.operation) {
        char operation_name[64];
        int error = guest_copy_string(memory, request.operation, operation_name, sizeof(operation_name));
        if (error) return error;
        operation = darwin_sandbox_mach_operation(operation_name);
        unsigned shm_operation = darwin_sandbox_shm_operation(operation_name);
        unsigned path_operation = darwin_sandbox_path_operation(operation_name);
        unsigned service_operation = darwin_sandbox_service_operation(operation_name);
        if (service_operation) {
            operation = service_operation;
            if (!darwin_sandbox_service_filter(operation, request.filter)) return -LINUX_ENOSYS;
            if (request.filter != DARWIN_SANDBOX_NO_FILTER) {
                uint64_t address = request.argument;
                if (request.filter == DARWIN_SANDBOX_NOTIFICATION_NAME &&
                    guest_copy_in(memory, address, &address, sizeof(address))) return -LINUX_EFAULT;
                error = guest_copy_string(memory, address, argument, sizeof(argument));
                if (error) return error;
            }
        } else if (shm_operation) {
            if (request.filter != DARWIN_SANDBOX_POSIX_NAME) return -LINUX_ENOSYS;
            operation = shm_operation;
            error = guest_copy_string(memory, request.argument, argument, 256);
            if (error) return error;
        } else if (path_operation) {
            if (request.filter != DARWIN_SANDBOX_PATH || !task->process->files) return -LINUX_ENOSYS;
            operation = path_operation;
            char path[DARWIN_PATH_MAX];
            error = guest_copy_string(memory, request.argument, path, sizeof(path));
            if (error) return error;
            KernelPath resolved;
            error = kernel_path_resolve(task->process->files, KERNEL_AT_FDCWD, path, KERNEL_PATH_FOLLOW, &resolved);
            if (!error) {
                error = kernel_path_guest_name(&resolved, argument, sizeof(argument));
                if (!error) mount_path = kernel_mount_relative_path(resolved.mount, argument);
                kernel_path_release(&resolved);
            } else if (error == -LINUX_ENOENT) {
                // Allow sandbox_check on a not-yet-created leaf by resolving its parent directory.
                const char *slash = strrchr(path, '/');
                if (slash && slash[1]) {
                    char parent[DARWIN_PATH_MAX];
                    size_t plen = (slash == path) ? 1 : (size_t)(slash - path);
                    if (plen < sizeof(parent)) {
                        memcpy(parent, path, plen);
                        parent[plen] = 0;
                        if (!kernel_path_resolve(task->process->files, KERNEL_AT_FDCWD, parent,
                                                 KERNEL_PATH_FOLLOW, &resolved)) {
                            char pcanon[DARWIN_PATH_MAX];
                            if (!kernel_path_guest_name(&resolved, pcanon, sizeof(pcanon))) {
                                size_t clen = strlen(pcanon);
                                size_t llen = strlen(slash + 1);
                                int need_slash = !(clen == 1 && pcanon[0] == '/');
                                if (clen + (size_t)need_slash + llen < sizeof(argument)) {
                                    memcpy(argument, pcanon, clen);
                                    if (need_slash) argument[clen++] = '/';
                                    memcpy(argument + clen, slash + 1, llen + 1);
                                    mount_path = kernel_mount_relative_path(resolved.mount, argument);
                                    error = 0;
                                }
                            }
                            kernel_path_release(&resolved);
                        }
                    }
                }
            }
            if (error) return error;
        } else if (!operation) {
            if (!strncmp(operation_name, "iokit-", 6)) {
                uint64_t decision = 0;
                return guest_copy_out(memory, request.decision, &decision, sizeof(decision));
            }
            if (!by_reference) {
                int32_t version = request.flags & DARWIN_SANDBOX_CHECK_AUDIT ? (int32_t)request.pid_version : -1;
                int sandboxed = kernel_ptable_check_darwin_sandbox(kernel_cred_table(task->process),
                    task->process->pid, (int32_t)request.pid, version, 0, 0, NULL, NULL);
                if (sandboxed < 0) return sandboxed;
                if (sandboxed == 0) {
                    uint64_t decision = 0;
                    return guest_copy_out(memory, request.decision, &decision, sizeof(decision));
                }
            }
            return -LINUX_ENOSYS;
        } else if (request.filter != DARWIN_SANDBOX_NO_FILTER) {
            if (!darwin_sandbox_is_name_filter(request.filter)) return -LINUX_ENOSYS;
            error = guest_copy_string(memory, request.argument, argument, 256);
            if (error) return error;
        }
    } else if (request.filter || request.argument) {
        return -LINUX_EINVAL;
    }
    const char *name = operation ? argument : NULL;
    int result;
    if (by_reference) {
        if (request.pid) return -LINUX_EINVAL;
        result = darwin_sandbox_reference_check(task, request.pid_version, operation, (unsigned)request.filter, name, mount_path);
    } else {
        int32_t version = request.flags & DARWIN_SANDBOX_CHECK_AUDIT ? (int32_t)request.pid_version : -1;
        result = kernel_ptable_check_darwin_sandbox(kernel_cred_table(task->process), task->process->pid,
            (int32_t)request.pid, version, operation, (unsigned)request.filter, name, mount_path);
    }
    if (result < 0) return result;
    uint64_t decision = (uint64_t)result;
    return guest_copy_out(memory, request.decision, &decision, sizeof(decision));
}

static int darwin_sandbox_passthrough_access(KernelTask *task, uint64_t address) {
    enum { PASSTHROUGH_OWNED = 0x100u };
    const GuestMemory *memory = task->process->memory;
    KernelFiles *files = task->process->files;
    if (!files) return -LINUX_ENOSYS;
    struct { int64_t fd; uint64_t mode; } req;
    if (guest_copy_in(memory, address, &req, sizeof(req))) return -LINUX_EFAULT;
    if (req.fd < 0 || req.fd > INT32_MAX) return -LINUX_EBADF;
    const GuestFdResource *resource = guest_fd_get(files->table, (int)req.fd);
    if (!resource || !resource->ops || !resource->ops->stat) return -LINUX_EBADF;
    int require_owner = (req.mode & PASSTHROUGH_OWNED) != 0;
    uint64_t posix_mode = 0;
    int mode_err = darwin_translate_access_mode(task, req.mode & ~(uint64_t)PASSTHROUGH_OWNED, 1, &posix_mode);
    if (mode_err) return mode_err;
    KernelStat st = {0};
    int err = resource->ops->stat(resource->metadata, &st);
    if (err) return err;
    if (posix_mode & 2u) {
        char path[DARWIN_PATH_MAX];
        if (!kernel_files_describe_file(files, resource, path, sizeof(path))) {
            const char *rest = NULL;
            const KernelMount *mount = kernel_files_find_mount(files, path, &rest);
            if (mount && (mount->flags & KERNEL_MOUNT_READ_ONLY)) return -LINUX_EROFS;
        }
    }
    const KernelCredentials *cred = kernel_task_cred(task);
    if (require_owner && cred->euid != 0 && cred->euid != st.uid) return -LINUX_EACCES;
    int is_dir = (st.mode & KERNEL_S_IFMT) == KERNEL_S_IFDIR;
    uint32_t rwx;
    if (cred->euid == 0) {
        rwx = 4u | 2u | ((is_dir || (st.mode & 0111u)) ? 1u : 0u);
    } else {
        uint32_t shift = (cred->euid == st.uid) ? 6u : ((cred->egid == st.gid) ? 3u : 0u);
        rwx = (st.mode >> shift) & 7u;
    }
    if (((posix_mode & 4u) && !(rwx & 4u)) ||
        ((posix_mode & 2u) && !(rwx & 2u)) ||
        ((posix_mode & 1u) && !(rwx & 1u))) {
        return -LINUX_EACCES;
    }
    return 0;
}

static int darwin_mac_syscall(KernelTask *task, const DarwinHost *darwin,
                              const uint64_t args[8]) {
    enum { RESPONSIBILITY_GET = 180 };
    const GuestMemory *memory = task->process->memory;
    char policy[128];
    int error = guest_copy_string(memory, args[0], policy, sizeof(policy));
    if (error) return error;
    if (!strcmp(policy, "Sandbox")) {
        switch (args[1]) {
        case DARWIN_SANDBOX_APPLY_PROFILE: return darwin_sandbox_apply(task, darwin, args[2]);
        case DARWIN_SANDBOX_APPLY_BUILTIN: case DARWIN_SANDBOX_QUERY_BUILTIN:
            return darwin_sandbox_builtin(task, darwin, args[2], args[1] == DARWIN_SANDBOX_APPLY_BUILTIN);
        case DARWIN_SANDBOX_CHECK: return darwin_sandbox_check(task, args[2]);
        case DARWIN_SANDBOX_REFERENCE_RETAIN: return darwin_sandbox_reference_retain(task, args[2]);
        case DARWIN_SANDBOX_REFERENCE_RELEASE: return darwin_sandbox_reference_release(task, args[2]);
        case DARWIN_SANDBOX_SANDCASTLE_PATTERN_SET: {
            struct { uint64_t kind, address, size; } req;
            if (guest_copy_in(memory, args[2], &req, sizeof(req))) return -LINUX_EFAULT;
            if (req.size && guest_memory_prefix(memory, (GuestAddress){req.address}, req.size, GUEST_READ) != req.size)
                return -LINUX_EFAULT;
            return 0;
        }
        case DARWIN_SANDBOX_EXTENSION_ISSUE: case DARWIN_SANDBOX_EXTENSION_CONSUME:
        case DARWIN_SANDBOX_EXTENSION_RELEASE: return darwin_container_extension(task, darwin, args[1], args[2]);
        case DARWIN_SANDBOX_PASSTHROUGH_ACCESS: return darwin_sandbox_passthrough_access(task, args[2]);
        case DARWIN_SANDBOX_REGISTER_APP_CONTAINER: return darwin_register_app_container(task, args[2]);
        case DARWIN_SANDBOX_CHECK_APP_CONTAINER: return darwin_check_app_container(task, args[2]);
        case DARWIN_SANDBOX_SET_STORAGE_LABEL: return darwin_rootless_storage(task, args[2]);
        default: return -LINUX_ENOSYS;
        }
    }
    if (!strcmp(policy, "AMFI") && args[1] == 90) {
        struct { uint64_t input_flags, output_ptr; } req;
        if (guest_copy_in(memory, args[2], &req, sizeof(req))) return -LINUX_EFAULT;
        if (!req.output_ptr) return -LINUX_EINVAL;
        uint64_t out_flags = 0x1ff;
        return guest_copy_out(memory, req.output_ptr, &out_flags, sizeof(out_flags)) ? -LINUX_EFAULT : 0;
    }
    if (!strcmp(policy, "AMFI") && args[1] == 102) return 0; // LWCR constraint validation
    if (!strcmp(policy, "Quarantine") && (args[1] == 84 || args[1] == 87 || args[1] == 181)) return 0;
    if (strcmp(policy, "Quarantine") || args[1] != RESPONSIBILITY_GET) return -LINUX_ENOSYS;
    struct { int64_t pid; uint64_t out_pid, out_identity, reserved[2]; } query;
    if (guest_copy_in(memory, args[2], &query, sizeof(query))) return -LINUX_EFAULT;
    if (query.pid < 1 || query.pid > INT32_MAX || query.reserved[0] || query.reserved[1]) return -LINUX_EINVAL;
    uint64_t pid, identity;
    error = kernel_ptable_darwin_responsibility(kernel_cred_table(task->process), task->process->pid,
                                                (int32_t)query.pid, &pid, &identity);
    if (error) return error;
    if (query.out_pid && guest_copy_out(memory, query.out_pid, &pid, sizeof(pid))) return -LINUX_EFAULT;
    return query.out_identity ? guest_copy_out(memory, query.out_identity, &identity, sizeof(identity)) : 0;
}

static int64_t darwin_spawn(KernelTask *task, const DarwinHost *darwin, const uint64_t args[8]) {
    const GuestMemory *memory = task->process->memory;
    if (!darwin->spawn) return -LINUX_ENOSYS;
    if (args[0] && guest_memory_prefix(memory, (GuestAddress){args[0]}, sizeof(int32_t), GUEST_WRITE) != sizeof(int32_t))
        return -LINUX_EFAULT;
    enum { ATTRIBUTE, FILE_ACTIONS, PORT_ACTIONS, MAC_EXTENSIONS, COALITIONS,
           PERSONA, POSIX_CREDENTIALS, SUBSYSTEM_ROOT, CONCLAVE, SPAWN_DESC_FIELDS };
    struct { uint64_t size, address; } descriptor[SPAWN_DESC_FIELDS] = {0};
    if (args[2] && guest_copy_in(memory, args[2], descriptor, sizeof(descriptor))) return -LINUX_EFAULT;
    if (descriptor[SUBSYSTEM_ROOT].size || descriptor[SUBSYSTEM_ROOT].address)
        return -LINUX_EOPNOTSUPP;
    // XNU consumes the conclave ID only when Exclaves are available. A VMIA guest
    // has no Exclaves, so continue with the ordinary spawn without importing the ID.

    DarwinSpawnRequest request = {.exec = {args[1], args[3], args[4]}};
    if (descriptor[PERSONA].size || descriptor[PERSONA].address) {
        struct { uint32_t id, flags, uid, gid, ngroups, groups[16], gmuid; } persona = {0};
        if (descriptor[PERSONA].size < 20 || descriptor[PERSONA].size > sizeof(persona)) return -LINUX_EINVAL;
        if (guest_copy_in(memory, descriptor[PERSONA].address, &persona, (size_t)descriptor[PERSONA].size))
            return -LINUX_EFAULT;
        if (persona.flags & 0x10000u) { request.set_uid = 1; request.uid = persona.uid; }
        if (persona.flags & 0x20000u) { request.set_gid = 1; request.gid = persona.gid; }
        if (persona.flags & 0x40000u) {
            if (persona.ngroups > 16) return -LINUX_EINVAL;
            request.set_groups = 1;
            request.ngroups = persona.ngroups;
            memcpy(request.groups, persona.groups, persona.ngroups * sizeof(uint32_t));
        }
    }
    if (descriptor[POSIX_CREDENTIALS].size || descriptor[POSIX_CREDENTIALS].address) {
        struct { uint32_t flags, uid, gid, ngroups, groups[16], gmuid; char login[256]; } pcred = {0};
        if (descriptor[POSIX_CREDENTIALS].size < 16 || descriptor[POSIX_CREDENTIALS].size > sizeof(pcred))
            return -LINUX_EINVAL;
        if (guest_copy_in(memory, descriptor[POSIX_CREDENTIALS].address, &pcred,
                          (size_t)descriptor[POSIX_CREDENTIALS].size))
            return -LINUX_EFAULT;
        if (pcred.flags & 0x10000u) { request.set_uid = 1; request.uid = pcred.uid; }
        if (pcred.flags & 0x20000u) { request.set_gid = 1; request.gid = pcred.gid; }
        if (pcred.flags & 0x40000u) {
            if (pcred.ngroups > 16) return -LINUX_EINVAL;
            request.set_groups = 1;
            request.ngroups = pcred.ngroups;
            memcpy(request.groups, pcred.groups, pcred.ngroups * sizeof(uint32_t));
        }
        if (pcred.flags & 0x100000u) {
            request.set_login = 1;
            memcpy(request.login, pcred.login, sizeof(request.login) - 1);
            request.login[sizeof(request.login) - 1] = '\0';
        }
    }
    if (descriptor[MAC_EXTENSIONS].size || descriptor[MAC_EXTENSIONS].address) {
        int error = darwin_spawn_mac(memory, descriptor[MAC_EXTENSIONS].address, descriptor[MAC_EXTENSIONS].size,
                                     &request);
        if (error) return error;
    }
    if (descriptor[COALITIONS].size) {
        struct { uint64_t id; uint32_t role, reserved1; uint64_t reserved2; } membership[KERNEL_DARWIN_COALITION_TYPES];
        if (descriptor[COALITIONS].size != sizeof(membership)) return -LINUX_EINVAL;
        if (guest_copy_in(memory, descriptor[COALITIONS].address, membership, sizeof(membership))) return -LINUX_EFAULT;
        for (unsigned i = 0; i < KERNEL_DARWIN_COALITION_TYPES; ++i) {
            if (membership[i].reserved1 || membership[i].reserved2) return -LINUX_EINVAL;
            request.coalitions.id[i] = membership[i].id;
            request.coalitions.role[i] = membership[i].role;
        }
    }
    if (descriptor[ATTRIBUTE].size) {
        struct { uint16_t flags, pad; uint32_t defaults, mask; int32_t pgroup; } attribute = {0};
        if (descriptor[ATTRIBUTE].size < 12) return -LINUX_EINVAL;
        size_t copy_sz = descriptor[ATTRIBUTE].size < sizeof(attribute) ? descriptor[ATTRIBUTE].size : sizeof(attribute);
        if (guest_copy_in(memory, descriptor[ATTRIBUTE].address, &attribute, copy_sz))
            return -LINUX_EFAULT;
        const uint16_t supported = DARWIN_SPAWN_SETPGROUP | DARWIN_SPAWN_DEFAULT_SIGNALS |
                                   DARWIN_SPAWN_SIGNAL_MASK | DARWIN_SPAWN_SETEXEC | DARWIN_SPAWN_CLOEXEC_DEFAULT |
                                   0x0100 | 0x0200 | 0x0400 | 0x0800;
        if (attribute.flags & ~supported) return -LINUX_EOPNOTSUPP;
        request.flags = attribute.flags;
        request.set_exec = (attribute.flags & DARWIN_SPAWN_SETEXEC) != 0;
        request.default_signals = attribute.defaults;
        request.signal_mask = attribute.mask;
        request.pgroup = attribute.pgroup;
    }
    if (request.set_exec && (request.coalitions.id[0] || request.coalitions.id[1]))
        return -LINUX_EOPNOTSUPP;
    if (!request.set_exec) {
        int error = kernel_ptable_darwin_sandbox_fork(kernel_cred_table(task->process), task->process->pid);
        if (error) return error;
    }
    uint32_t watchports[DARWIN_SPAWN_PORT_ACTION_MAX], watchport_count = 0;
    if (descriptor[PORT_ACTIONS].size || descriptor[PORT_ACTIONS].address) {
        kernel_darwin_abi_lock(task->process);
        int error = darwin_spawn_ports(task, descriptor[PORT_ACTIONS].address, descriptor[PORT_ACTIONS].size,
                                       &request, watchports, &watchport_count);
        kernel_darwin_abi_unlock(task->process);
        if (error) return error;
    }

    if (descriptor[FILE_ACTIONS].size) {
        struct { uint32_t allocated, count; } header;
        uint64_t address = descriptor[FILE_ACTIONS].address;
        if (descriptor[FILE_ACTIONS].size < sizeof(header)) return -LINUX_EINVAL;
        if (guest_copy_in(memory, address, &header, sizeof(header))) return -LINUX_EFAULT;
        if (header.count > header.allocated || header.count > GUEST_FD_LIMIT ||
            descriptor[FILE_ACTIONS].size != sizeof(header) + (uint64_t)header.count * sizeof(*request.files))
            return -LINUX_EINVAL;
        if (header.count) {
            const size_t bytes = (size_t)header.count * sizeof(*request.files);
            request.files = malloc(bytes);
            if (!request.files) return -LINUX_ENOMEM;
            if (guest_copy_in(memory, address + sizeof(header), request.files, bytes)) {
                free(request.files);
                return -LINUX_EFAULT;
            }
        }
        request.file_count = header.count;
        for (uint32_t i = 0; i < request.file_count; ++i) {
            const DarwinSpawnFileAction *action = &request.files[i];
            if (action->type < DARWIN_SPAWN_OPEN ||
                (action->type > DARWIN_SPAWN_INHERIT && action->type != DARWIN_SPAWN_CHDIR &&
                 action->type != DARWIN_SPAWN_FCHDIR) ||
                (action->type == DARWIN_SPAWN_OPEN && !memchr(action->path, 0, sizeof(action->path))) ||
                (action->type == DARWIN_SPAWN_CHDIR && !memchr(action->directory, 0, sizeof(action->directory)))) {
                free(request.files);
                return -LINUX_EOPNOTSUPP;
            }
        }
    }
    int64_t result = darwin->spawn(task, &request);
    free(request.files);
    if (result <= 0) return result;
    int32_t pid = (int32_t)result;
    darwin_spawn_attach_watchports(task, pid, watchports, watchport_count);
    return args[0] ? guest_copy_out(memory, args[0], &pid, sizeof(pid)) : 0;
}

static int darwin_sigaction(KernelTask *task, const uint64_t args[8]) {
    const GuestMemory *memory = task->process->memory;
    int signum = (int)(int32_t)args[0];
    if (signum < 1 || signum >= 32) return -LINUX_EINVAL;
    uint64_t linux_mask = kernel_darwin_signal_mask(UINT64_C(1) << (unsigned)(signum - 1), 0);
    if (!linux_mask) return -LINUX_EINVAL;
    int linux_sig = __builtin_ctzll(linux_mask) + 1;
    if (args[1] && (linux_sig == KERNEL_SIGKILL || linux_sig == KERNEL_SIGSTOP)) return -LINUX_EINVAL;
    enum {
        D_SA_ONSTACK = 0x0001, D_SA_RESTART = 0x0002, D_SA_RESETHAND = 0x0004,
        D_SA_NOCLDSTOP = 0x0008, D_SA_NODEFER = 0x0010, D_SA_NOCLDWAIT = 0x0020, D_SA_SIGINFO = 0x0040,
        L_SA_NOCLDSTOP = 0x00000001u, L_SA_NOCLDWAIT = 0x00000002u, L_SA_SIGINFO = 0x00000004u,
        L_SA_ONSTACK = 0x08000000u, L_SA_RESTART = 0x10000000u, L_SA_NODEFER = 0x40000000u,
        L_SA_RESETHAND = 0x80000000u,
    };
    struct { uint64_t handler, tramp; uint32_t mask; int32_t flags; } nsa = {0};
    if (args[1] && guest_copy_in(memory, args[1], &nsa, sizeof(nsa))) return -LINUX_EFAULT;
    if (args[2]) {
        const LinuxSigAction *cur = kernel_signal_action(task->process, linux_sig);
        uint32_t dflags = 0;
        if (cur->flags & L_SA_ONSTACK) dflags |= D_SA_ONSTACK;
        if (cur->flags & L_SA_RESTART) dflags |= D_SA_RESTART;
        if (cur->flags & L_SA_RESETHAND) dflags |= D_SA_RESETHAND;
        if (cur->flags & L_SA_NOCLDSTOP) dflags |= D_SA_NOCLDSTOP;
        if (cur->flags & L_SA_NODEFER) dflags |= D_SA_NODEFER;
        if (cur->flags & L_SA_NOCLDWAIT) dflags |= D_SA_NOCLDWAIT;
        if (cur->flags & L_SA_SIGINFO) dflags |= D_SA_SIGINFO;
        struct { uint64_t handler; uint32_t mask; int32_t flags; } osa = {
            .handler = cur->handler,
            .mask = (uint32_t)kernel_darwin_signal_mask(cur->mask, 1),
            .flags = (int32_t)dflags,
        };
        if (guest_copy_out(memory, args[2], &osa, sizeof(osa))) return -LINUX_EFAULT;
    }
    if (args[1]) {
        uint64_t lflags = 0;
        if (nsa.flags & D_SA_ONSTACK) lflags |= L_SA_ONSTACK;
        if (nsa.flags & D_SA_RESTART) lflags |= L_SA_RESTART;
        if (nsa.flags & D_SA_RESETHAND) lflags |= L_SA_RESETHAND;
        if (nsa.flags & D_SA_NOCLDSTOP) lflags |= L_SA_NOCLDSTOP;
        if (nsa.flags & D_SA_NODEFER) lflags |= L_SA_NODEFER;
        if (nsa.flags & D_SA_NOCLDWAIT) lflags |= L_SA_NOCLDWAIT;
        if (nsa.flags & D_SA_SIGINFO) lflags |= L_SA_SIGINFO;
        LinuxSigAction update = {
            .handler = nsa.handler,
            .flags = lflags,
            .restorer = nsa.tramp,
            .mask = kernel_darwin_signal_mask(nsa.mask, 0),
        };
        return kernel_signal_set_action(task->process, linux_sig, update);
    }
    return 0;
}

static int darwin_sigprocmask(KernelTask *task, const uint64_t args[8]) {
    enum { BLOCK = 1, UNBLOCK = 2, SET_MASK = 3 };
    const GuestMemory *memory = task->process->memory;
    uint32_t next = 0;
    if (args[1]) {
        if (args[0] < BLOCK || args[0] > SET_MASK) return -LINUX_EINVAL;
        if (guest_copy_in(memory, args[1], &next, sizeof(next))) return -LINUX_EFAULT;
    }
    uint64_t previous = task->signal_mask;
    uint32_t old = (uint32_t)kernel_darwin_signal_mask(previous, 1);
    if (args[2] && guest_copy_out(memory, args[2], &old, sizeof(old))) return -LINUX_EFAULT;
    if (args[1]) {
        uint64_t mask = kernel_darwin_signal_mask(next, 0);
        if (args[0] == BLOCK) mask |= previous;
        if (args[0] == UNBLOCK) mask = previous & ~mask;
        kernel_signal_swap_mask(task, mask);
    }
    return 0;
}

static int darwin_sysctl_kern_proc(KernelTask *task, const int *mib, size_t count, const uint64_t args[6]) {
    enum {
        KERN_PROC_ALL = 0, KERN_PROC_PID = 1, KERN_PROC_PGRP = 2, KERN_PROC_UID = 5, KERN_PROC_RUID = 6,
        KINFO_PROC_SIZE = 648, P_LP64 = 0x00004000, SRUN = 2, SSTOP = 4, SZOMB = 5,
    };
    if (args[4]) return -LINUX_EPERM;
    const GuestMemory *memory = task->process->memory;
    KernelProcessTable *table = kernel_cred_table(task->process);
    if (!table) return -LINUX_ENOENT;
    int which = mib[2];
    if (which != KERN_PROC_ALL && which != KERN_PROC_PID && which != KERN_PROC_PGRP &&
        which != KERN_PROC_UID && which != KERN_PROC_RUID)
        return -LINUX_ENOENT;
    if (which != KERN_PROC_ALL && count < 4) return -LINUX_EINVAL;
    static const char *const names[] = {
        [KERN_PROC_ALL] = "kern.proc.all", [KERN_PROC_PID] = "kern.proc.pid", [KERN_PROC_PGRP] = "kern.proc.pgrp",
        [KERN_PROC_UID] = "kern.proc.uid", [KERN_PROC_RUID] = "kern.proc.ruid",
    };
    int access = kernel_ptable_darwin_sandbox_sysctl(table, task->process->pid, names[which], 0);
    if (access) return access > 0 ? -LINUX_EPERM : access;
    int32_t ids[512];
    int n = 0;
    if (which == KERN_PROC_PID) {
        ids[0] = mib[3];
        n = 1;
    } else {
        n = kernel_ptable_darwin_listpids(table, task->process->pid, 1 /* PROC_ALL_PIDS */, 0, ids, 512);
        if (n < 0) return n;
    }
    uint64_t avail = 0;
    if (args[3] && guest_copy_in(memory, args[3], &avail, sizeof(avail))) return -LINUX_EFAULT;
    size_t out_count = 0;
    size_t max_entries = args[2] ? (size_t)(avail / KINFO_PROC_SIZE) : 0;
    int truncated = 0;
    for (int i = 0; i < n; ++i) {
        KernelPidRecord rec = {0};
        if (kernel_ptable_darwin_pidinfo(table, task->process->pid, ids[i], 0, NULL, &rec)) continue;
        uint32_t ruid = kernel_cred_guest_id(task, KERNEL_UID_MAP, rec.cred.uid);
        uint32_t rgid = kernel_cred_guest_id(task, KERNEL_GID_MAP, rec.cred.gid);
        uint32_t euid = kernel_cred_guest_id(task, KERNEL_UID_MAP, rec.cred.euid);
        uint32_t egid = kernel_cred_guest_id(task, KERNEL_GID_MAP, rec.cred.egid);
        if (which == KERN_PROC_PGRP && rec.pgid != mib[3]) continue;
        if (which == KERN_PROC_UID && euid != (uint32_t)mib[3]) continue;
        if (which == KERN_PROC_RUID && ruid != (uint32_t)mib[3]) continue;
        if (args[2]) {
            if (out_count < max_entries) {
                uint8_t kp[KINFO_PROC_SIZE];
                memset(kp, 0, sizeof(kp));
                uint32_t p_flag = P_LP64;
                uint8_t p_stat = rec.state == KERNEL_PID_STOPPED ? SSTOP :
                                 rec.state == KERNEL_PID_ZOMBIE ? SZOMB : SRUN;
                int32_t p_pid = rec.id, e_ppid = rec.parent, e_pgid = rec.pgid;
                memcpy(kp + 32, &p_flag, sizeof(p_flag));
                kp[36] = p_stat;
                memcpy(kp + 40, &p_pid, sizeof(p_pid));
                char path[256] = {0};
                if (!kernel_ptable_darwin_pidpath(table, task->process->pid, ids[i], path, sizeof(path)) && path[0]) {
                    const char *base = strrchr(path, '/');
                    base = base ? base + 1 : path;
                    size_t blen = strlen(base);
                    if (blen > 16) blen = 16;
                    memcpy(kp + 243, base, blen);
                }
                memcpy(kp + 392, &ruid, sizeof(ruid));
                memcpy(kp + 400, &rgid, sizeof(rgid));
                memcpy(kp + 420, &euid, sizeof(euid));
                memcpy(kp + 428, &egid, sizeof(egid));
                memcpy(kp + 560, &e_ppid, sizeof(e_ppid));
                memcpy(kp + 564, &e_pgid, sizeof(e_pgid));
                if (guest_copy_out(memory, args[2] + (uint64_t)out_count * KINFO_PROC_SIZE, kp, sizeof(kp)))
                    return -LINUX_EFAULT;
            } else {
                truncated = 1;
            }
        }
        ++out_count;
    }
    uint64_t total = (uint64_t)(truncated ? max_entries : out_count) * KINFO_PROC_SIZE;
    if (args[3] && guest_copy_out(memory, args[3], &total, sizeof(total))) return -LINUX_EFAULT;
    return truncated ? -LINUX_ENOMEM : 0;
}

static int darwin_sysctl(KernelTask *task, const DarwinHost *darwin, const uint64_t args[6], int byname) {
    const GuestMemory *memory = task->process->memory;
    KernelProcessTable *table = kernel_cred_table(task->process);
    enum { BOOTARGS, OSTYPE, OSRELEASE, VERSION, OSVERSION, OSPRODUCTVERSION,
           OSRELEASETYPE, IOSSUPPORTVERSION,
           PAGE_SIZE, PAGE_SIZE_COMPAT, PAGE_SIZE_32, MAXPROC, HOSTNAME, HOSTID, BOOTTIME, BOOTSESSIONUUID, WQ_MAX_THREADS, NETBOOT, MEMPATH,
           MEMSIZE, HW_NCPU, HW_MODEL, HW_MACHINE, HW_PRODUCT, HW_TARGET, HW_TARGETTYPE,
           HW_CPUTYPE, HW_CPUSUBTYPE, HW_CPUFAMILY, HW_OPTIONAL_ARM64, HW_CPU64BIT_CAPABLE,
           SANDBOX_SENTINEL, PRNG_RESEED, PRNG_SCHED_RESEED,
           PRNG_SCHED_MAX_SAMPLES, HV_VMM_PRESENT, WILLSHUTDOWN, SAFEBOOT, VFS_VFSIDLIST };
    static const int guest_mibs[][2] = {
        [OSTYPE] = {1, 1},   // CTL_KERN, KERN_OSTYPE
        [VERSION] = {1, 4},  // CTL_KERN, KERN_VERSION
        // HW_PAGESIZE has a distinct name and 32-bit result on arm64 Darwin.
        [PAGE_SIZE_COMPAT] = {6, 7},
        [MAXPROC] = {1, 6},   // CTL_KERN, KERN_MAXPROC
        [HOSTNAME] = {1, 10}, // CTL_KERN, KERN_HOSTNAME
        [HOSTID] = {1, 11},   // CTL_KERN, KERN_HOSTID
        [BOOTTIME] = {1, 21}, // CTL_KERN, KERN_BOOTTIME
        [BOOTSESSIONUUID] = {1, 0x10001}, // VMIA's number for kern.bootsessionuuid
        [WQ_MAX_THREADS] = {1, 0x10002},  // VMIA's number for kern.wq_max_threads
        [SANDBOX_SENTINEL] = {1, 0x10003}, // VMIA's number for security.mac.sandbox.sentinel
        [PRNG_RESEED] = {1, 0x10004}, // VMIA's number for kern.prng.user_reseed_count
        [PRNG_SCHED_RESEED] = {1, 0x10005}, // VMIA's number for kern.prng.scheduled_reseed_count
        [PRNG_SCHED_MAX_SAMPLES] = {1, 0x10006}, // VMIA's number for kern.prng.scheduled_reseed_max_sample_count
        [HV_VMM_PRESENT] = {1, 0x10007}, // VMIA's number for kern.hv_vmm_present
        [WILLSHUTDOWN] = {1, 0x10008},   // VMIA's number for kern.willshutdown
        [SAFEBOOT] = {1, 0x10009},       // VMIA's number for kern.safeboot
        [VFS_VFSIDLIST] = {14, 0x10001}, // VMIA's number for vfs.generic.vfsidlist
        [NETBOOT] = {1, 40},  // CTL_KERN, KERN_NETBOOT
        [MEMPATH] = {6, 0x10000}, // VMIA's number for the dynamically assigned hw.mempath
        [MEMSIZE] = {6, 24},  // CTL_HW, HW_MEMSIZE
        [HW_NCPU] = {6, 3},   // CTL_HW, HW_NCPU
        [HW_MODEL] = {6, 2},  // CTL_HW, HW_MODEL
        [HW_MACHINE] = {6, 1}, // CTL_HW, HW_MACHINE
        [HW_PRODUCT] = {6, 25}, // CTL_HW, HW_PRODUCT
        [HW_TARGET] = {6, 26}, // CTL_HW, HW_TARGET
        [HW_TARGETTYPE] = {6, 0x10008}, // hw.targettype
        [HW_CPUTYPE] = {6, 0x10009},
        [HW_CPUSUBTYPE] = {6, 0x1000a},
        [HW_CPUFAMILY] = {6, 0x1000b},
        [HW_OPTIONAL_ARM64] = {6, 0x1000c},
        [HW_CPU64BIT_CAPABLE] = {6, 0x1000d},
    };
    static const char *const supported[] = {
        [BOOTARGS] = "kern.bootargs", [OSTYPE] = "kern.ostype", [OSRELEASE] = "kern.osrelease",
        [VERSION] = "kern.version", [OSVERSION] = "kern.osversion",
        [OSPRODUCTVERSION] = "kern.osproductversion",
        [OSRELEASETYPE] = "kern.osreleasetype", [IOSSUPPORTVERSION] = "kern.iossupportversion",
        [PAGE_SIZE] = "hw.pagesize", [PAGE_SIZE_COMPAT] = "hw.pagesize_compat",
        [PAGE_SIZE_32] = "hw.pagesize32", [MAXPROC] = "kern.maxproc",
        [HOSTNAME] = "kern.hostname", [HOSTID] = "kern.hostid", [BOOTTIME] = "kern.boottime",
        [BOOTSESSIONUUID] = "kern.bootsessionuuid", [WQ_MAX_THREADS] = "kern.wq_max_threads",
        [NETBOOT] = "kern.netboot",
        [MEMPATH] = "hw.mempath",
        [MEMSIZE] = "hw.memsize",
        [HW_NCPU] = "hw.ncpu",
        [HW_MODEL] = "hw.model",
        [HW_MACHINE] = "hw.machine",
        [HW_PRODUCT] = "hw.product",
        [HW_TARGET] = "hw.target",
        [HW_TARGETTYPE] = "hw.targettype",
        [HW_CPUTYPE] = "hw.cputype",
        [HW_CPUSUBTYPE] = "hw.cpusubtype",
        [HW_CPUFAMILY] = "hw.cpufamily",
        [HW_OPTIONAL_ARM64] = "hw.optional.arm64",
        [HW_CPU64BIT_CAPABLE] = "hw.cpu64bit_capable",
        [SANDBOX_SENTINEL] = "security.mac.sandbox.sentinel",
        [PRNG_RESEED] = "kern.prng.user_reseed_count",
        [PRNG_SCHED_RESEED] = "kern.prng.scheduled_reseed_count",
        [PRNG_SCHED_MAX_SAMPLES] = "kern.prng.scheduled_reseed_max_sample_count",
        [HV_VMM_PRESENT] = "kern.hv_vmm_present",
        [WILLSHUTDOWN] = "kern.willshutdown",
        [SAFEBOOT] = "kern.safeboot",
        [VFS_VFSIDLIST] = "vfs.generic.vfsidlist",
    };
    int mib[DARWIN_CTL_MAXNAME];
    size_t count = (size_t)args[1];
    char name[64] = {0};
    if (byname) {
        if (!count || count >= sizeof(name)) return -LINUX_EINVAL;
        if (guest_copy_in(memory, args[0], name, count)) return -LINUX_EFAULT;
    } else {
        if (!count || count > DARWIN_CTL_MAXNAME) return -LINUX_EINVAL;
        if (guest_copy_in(memory, args[0], mib, count * sizeof(*mib))) return -LINUX_EFAULT;
        // CTL_NET, PF_ROUTE, 0, family, NET_RT_IFLIST2, ifindex
        if (count == 6 && mib[0] == 4 && mib[1] == 17 && !mib[2] && mib[4] == 6) {
            if (args[4]) return -LINUX_EPERM;
            int access = kernel_ptable_darwin_sandbox_sysctl(table, task->process->pid, "net.route", 0);
            if (access) return access;
            if (!args[3]) return -LINUX_EFAULT;
            uint8_t list[KNET_INTERFACES * DARWIN_IFLIST_PER_INTERFACE];
            size_t length = darwin_device_iflist(task->process->instance, mib[3], mib[5], list);
            size_t capacity = length;
            if (args[2] && guest_copy_in(memory, args[3], &capacity, sizeof(capacity))) return -LINUX_EFAULT;
            size_t used = capacity < length ? capacity : length;
            if ((args[2] && used && guest_copy_out(memory, args[2], list, used)) ||
                guest_copy_out(memory, args[3], &used, sizeof(used))) return -LINUX_EFAULT;
            return used < length ? -LINUX_ENOMEM : 0;
        }
        if (count >= 3 && mib[0] == 1 && mib[1] == 14) // CTL_KERN, KERN_PROC
            return darwin_sysctl_kern_proc(task, mib, count, args);
    }
    int lookup = !byname && count == 2 && mib[0] == 0 && mib[1] == 3; // sysctlnametomib
    if (lookup) {
        if (!args[5] || args[5] >= sizeof(name)) return -LINUX_EINVAL;
        if (guest_copy_in(memory, args[4], name, (size_t)args[5])) return -LINUX_EFAULT;
    }
    char output[KERNEL_DARWIN_MEMPATH_BYTES] = {0};
    char mempath[KERNEL_DARWIN_MEMPATH_BYTES] = {0};
    char new_hostname[KERNEL_HOSTNAME_BYTES] = {0};
    int write_control = -1;
    size_t length = 0;
    for (size_t i = 0; i < sizeof(supported) / sizeof(supported[0]); ++i) {
        if ((byname || lookup) && strcmp(name, supported[i])) continue;
        if (!byname) {
            int candidate[DARWIN_CTL_MAXNAME];
            size_t size = DARWIN_CTL_MAXNAME;
            if (i < sizeof(guest_mibs) / sizeof(guest_mibs[0]) && guest_mibs[i][0]) {
                size = 2;
                memcpy(candidate, guest_mibs[i], sizeof(guest_mibs[i]));
            } else if (!darwin->sysctl_mib || darwin->sysctl_mib(supported[i], candidate, &size)) {
                continue;
            }
            if (lookup) {
                length = size * sizeof(*candidate);
                memcpy(output, candidate, length);
                break;
            }
            if (count != size || memcmp(mib, candidate, size * sizeof(*mib))) continue;
        }
        if (!args[4] || args[2] || args[3]) {
            int access = kernel_ptable_darwin_sandbox_sysctl(table, task->process->pid, supported[i], 0);
            if (access) return access > 0 ? -LINUX_EPERM : access;
        }
        if (args[4]) {
            if (i != HOSTNAME && i != MEMPATH) return -LINUX_EPERM;
            if (!kernel_cred_capable(kernel_task_cred(task), KERNEL_CAP_SYS_ADMIN)) return -LINUX_EPERM;
            int access = kernel_ptable_darwin_sandbox_sysctl(table, task->process->pid, supported[i], 1);
            if (access) return access > 0 ? -LINUX_EPERM : access;
            write_control = (int)i;
        }
        if (i == HOSTNAME) {
            char hostname[KERNEL_HOSTNAME_BYTES] = {0};
            kernel_ptable_hostname(table, hostname, 0);
            const char *previous = hostname[0] ? hostname : kernel_net_identity.hostname;
            length = strlen(previous) + 1;
            memcpy(output, previous, length);
            if (write_control == HOSTNAME) {
                if (!args[5] || args[5] >= sizeof(new_hostname)) return -LINUX_EINVAL;
                if (guest_copy_in(memory, args[4], new_hostname, args[5])) return -LINUX_EFAULT;
            }
        } else if (i == MEMPATH) {
            int error = kernel_ptable_darwin_mempath(table, output, 0);
            if (error) return error;
            length = strlen(output) + 1;
            if (write_control == MEMPATH) {
                if (kernel_task_cred(task)->euid) return -LINUX_EPERM;
                if (args[5] >= sizeof(mempath)) return -LINUX_EINVAL;
                if (args[5] && guest_copy_in(memory, args[4], mempath, args[5])) return -LINUX_EFAULT;
                if (*mempath && *mempath != '/') return -LINUX_EINVAL;
            }
        } else if (i == BOOTTIME) {
            int64_t real_ns = kernel_clock_realtime_ns();
            int64_t mono_ns = kernel_clock_monotonic_ns();
            int64_t boot_ns = real_ns > mono_ns ? real_ns - mono_ns : 0;
            struct { int64_t sec; int32_t usec; int32_t pad; } boottime = {
                .sec = boot_ns / 1000000000,
                .usec = (int32_t)((boot_ns % 1000000000) / 1000),
            };
            length = sizeof(boottime);
            memcpy(output, &boottime, length);
        } else if (i == HW_MODEL || i == HW_PRODUCT) {
            length = sizeof(DARWIN_PLATFORM_MODEL);
            memcpy(output, DARWIN_PLATFORM_MODEL, length);
        } else if (i == HW_TARGET) {
            length = sizeof(DARWIN_PLATFORM_TARGET);
            memcpy(output, DARWIN_PLATFORM_TARGET, length);
        } else if (i == HW_TARGETTYPE) {
            length = sizeof(DARWIN_PLATFORM_TARGET_TYPE);
            memcpy(output, DARWIN_PLATFORM_TARGET_TYPE, length);
        } else if (i == BOOTSESSIONUUID) {
            const KernelDarwinDevices *dev = task->process->instance ? task->process->instance->darwin_devices : NULL;
            const KernelDarwinIdentity *id = darwin_device_identity(dev);
            length = sizeof(id->boot_session);
            memcpy(output, id->boot_session, length);
        } else if (i == SANDBOX_SENTINEL) {
            static const char sentinel[] = ".sb-vmia0001";
            length = sizeof(sentinel);
            memcpy(output, sentinel, length);
        } else if (i == OSTYPE) {
            static const char ostype[] = "Darwin";
            length = sizeof(ostype);
            memcpy(output, ostype, length);
        } else if (i == BOOTARGS) {
            length = 1;
        } else if (i == PAGE_SIZE || i == PAGE_SIZE_32) {
            uint64_t page_size = memory->page_size;
            length = sizeof(page_size);
            memcpy(output, &page_size, length);
        } else if (i == VFS_VFSIDLIST) {
            KernelFiles *files = task->process->files;
            size_t max_entries = sizeof(output) / (2 * sizeof(int32_t));
            int32_t fsids[KERNEL_MOUNT_MAX * 2][2];
            size_t n = 0;
            for (unsigned m = 0; m < files->fs->mount_count && n < max_entries &&
                                 n < sizeof(fsids) / sizeof(fsids[0]); ++m) {
                const KernelMount *mount = &files->fs->mounts[m];
                if (mount->detached || !mount->ops->stat) continue;
                KernelStat st = {0};
                if (mount->ops->stat(mount->fs, mount->root, "", 1, &st) ||
                    (st.mode & KERNEL_S_IFMT) != KERNEL_S_IFDIR) continue;
                darwin_volume_identity(&st, mount);
                KernelStatfs status = {0};
                if (mount->ops->statfs && !mount->ops->statfs_needs_server)
                    (void)mount->ops->statfs(mount->fs, mount->root, "", &status);
                int is_devfs = !strcmp(mount->prefix, "/dev");
                int is_apfs = !is_devfs && mount->ops != &kernel_tmpfs_ops;
                uint32_t ftype = is_apfs ? 25u : (is_devfs ? 19u : 20u);
                fsids[n][0] = darwin_mount_fsid0(mount, mount->prefix, &status, st.dev);
                fsids[n][1] = status.f_fsid[1] ? status.f_fsid[1] : (int32_t)ftype;
                ++n;
            }
            length = n * sizeof(fsids[0]);
            if (length) memcpy(output, fsids, length);
        } else if (i == PAGE_SIZE_COMPAT || i == MAXPROC || i == HOSTID || i == WQ_MAX_THREADS || i == NETBOOT ||
                   i == PRNG_RESEED || i == PRNG_SCHED_RESEED || i == PRNG_SCHED_MAX_SAMPLES ||
                   i == HV_VMM_PRESENT || i == WILLSHUTDOWN || i == SAFEBOOT ||
                   i == HW_CPUTYPE || i == HW_CPUSUBTYPE || i == HW_CPUFAMILY ||
                   i == HW_OPTIONAL_ARM64 || i == HW_CPU64BIT_CAPABLE) {
            int value = i == PAGE_SIZE_COMPAT ? (int)memory->page_size :
                i == MAXPROC ? KERNEL_PID_SLOTS :
                i == WQ_MAX_THREADS ? 512 :
                (i == PRNG_RESEED || i == PRNG_SCHED_RESEED || i == HW_OPTIONAL_ARM64 || i == HW_CPU64BIT_CAPABLE) ? 1 :
                (i == HV_VMM_PRESENT || i == WILLSHUTDOWN || i == SAFEBOOT || i == HOSTID) ? 0 :
                i == HW_CPUTYPE ? 0x0100000c :
                i == HW_CPUSUBTYPE ? 2 :
                i == HW_CPUFAMILY ? 0x1b588bb3 :
                i == PRNG_SCHED_MAX_SAMPLES ? 1024 : kernel_ptable_darwin_external_root(table);
            length = sizeof(value);
            memcpy(output, &value, length);
        } else {
            length = sizeof(output);
            if (!darwin->sysctl_read) return -LINUX_ENOSYS;
            int error = darwin->sysctl_read(supported[i], output, &length);
            if (error) return error;
        }
        break;
    }
    if (!length) return -LINUX_ENOENT;
    if (!args[3] && args[2]) return -LINUX_EFAULT;
    if (args[3]) {
        size_t capacity = 0;
        if (args[2] && guest_copy_in(memory, args[3], &capacity, sizeof(capacity))) return -LINUX_EFAULT;
        size_t used = args[2] && capacity < length ? capacity : length;
        if ((args[2] && guest_copy_out(memory, args[2], output, used)) ||
            guest_copy_out(memory, args[3], &used, sizeof(used))) return -LINUX_EFAULT;
        if (used < length) return -LINUX_ENOMEM;
    }
    if (write_control == HOSTNAME) return kernel_ptable_hostname(table, new_hostname, 1);
    if (write_control == MEMPATH) return kernel_ptable_darwin_mempath(table, mempath, 1);
    return 0;
}

enum { DARWIN_EVFILT_READ = -1, DARWIN_EVFILT_WRITE = -2, DARWIN_EVFILT_PROC = -5 };

static int kevent_watch_process(KernelTask *task, uint64_t pid, uint32_t notes, unsigned previous) {
    KernelProcessTable *table = kernel_cred_table(task->process);
    KernelPidRecord record;
    if (!table || pid > INT32_MAX ||
        kernel_ptable_darwin_pidinfo(table, task->process->pid, (int32_t)pid, 1, NULL, &record))
        return -LINUX_ESRCH;
    return kernel_darwin_proc_watch(task, pid, notes, previous);
}

static void kevent_remove(KernelProcess *process, size_t slot) {
    DarwinAbiState *state = &process->darwin;
    if (state->kevents[slot].filter == DARWIN_EVFILT_PROC)
        kernel_ptable_unwatch(kernel_cred_table(process), process->pid, state->kevents[slot].process_watch);
    state->kevents[slot].active = 0;
}

// The lifecycle relay holds the same ABI lock as the scan and waiter insertion.
// A ready bit is only a hint. The reader checks ownership under the table lock.
void kernel_darwin_kevent_proc_ready(KernelProcess *process) {
    DarwinAbiState *state = &process->darwin;
    if (!state->kevent_waiters) return;
    for (size_t s = 0; s < sizeof(state->kevents) / sizeof(state->kevents[0]); ++s) {
        if (state->kevents[s].active && state->kevents[s].filter == DARWIN_EVFILT_PROC &&
            kernel_ptable_watch_ready(kernel_cred_table(process), state->kevents[s].process_watch))
            darwin_kevent_wake_all(state, state->kevents[s].kq);
    }
}

void kernel_darwin_kevent_proc_reset(KernelProcess *process) {
    DarwinAbiState *state = &process->darwin;
    for (size_t s = 0; s < sizeof(state->kevents) / sizeof(state->kevents[0]); ++s)
        if (state->kevents[s].active && state->kevents[s].filter == DARWIN_EVFILT_PROC)
            kevent_remove(process, s);
}

// A kqueue registration belongs to the descriptor. The underlying epoll watch
// can outlive it through a dup or an inherited file. Remove it while control()
// can still resolve the old descriptor, before close or dup2 changes the table.
static void darwin_kevent_detach(KernelTask *task, int fd, const uint64_t *guard) {
    KernelProcess *process = task->process;
    DarwinAbiState *state = &process->darwin;
    GuestFdTable *files = kernel_process_fds(process);
    if (!files || !state->abi_lock_ready) return;
    const GuestFdEventOps *events = process->host ? process->host->events : NULL;
    kernel_darwin_abi_lock(process);
    const GuestFileDescription *file = guest_fd_file(files, fd);
    unsigned flags = guest_file_guard_flags(file);
    if (file && (guard ? flags && guest_file_guard(file) == *guard : !(flags & GUEST_FD_GUARD_CLOSE))) {
        int cleared = 0;
        for (size_t s = 0; s < sizeof(state->kevents) / sizeof(state->kevents[0]); ++s) {
            if (!state->kevents[s].active) continue;
            int kq = state->kevents[s].kq;
            int filter = state->kevents[s].filter;
            if (kq == fd) {
                kevent_remove(process, s);
                cleared = 1;
            } else if ((filter == DARWIN_EVFILT_READ || filter == DARWIN_EVFILT_WRITE) &&
                       state->kevents[s].ident == (uint64_t)fd) {
                if (events && events->control)
                    (void)events->control(files, kq, GUEST_EVENT_DEL, fd, (GuestFdEvent){0});
                state->kevents[s].active = 0;
            }
        }
        if (cleared) darwin_kevent_wake_all(state, fd);
    }
    kernel_darwin_abi_unlock(process);
}

// kevent enters without the BSD syscall locks. A sibling's mmap or
// mprotect can replace the region table even for an unrelated address.
// Keep validation and copying together, outside the ABI lock. Never hold
// mm over event control or a wait: the result buffer may change meanwhile.
static int kevent_copy_in(KernelTask *task, uint64_t address, void *out, size_t size) {
    kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
    int error = guest_copy_in(task->process->memory, address, out, size);
    kernel_lock_release(task);
    return error;
}

static int64_t darwin_kevent(KernelTask *task, const DarwinHost *darwin, const uint64_t args[8], int is_64) {
    enum {
        EV_ADD = 0x0001, EV_DELETE = 0x0002, EV_ENABLE = 0x0004, EV_DISABLE = 0x0008,
        EV_ONESHOT = 0x0010, EV_CLEAR = 0x0020, EV_RECEIPT = 0x0040, EV_DISPATCH = 0x0080,
        EV_ERROR = 0x4000, EV_EOF = 0x8000,
        EVFILT_READ = DARWIN_EVFILT_READ, EVFILT_WRITE = DARWIN_EVFILT_WRITE, EVFILT_VNODE = -4, EVFILT_PROC = DARWIN_EVFILT_PROC,
        EVFILT_SIGNAL = -6, EVFILT_TIMER = -7, EVFILT_MACHPORT = -8, EVFILT_USER = -10,
        KEVENT_FLAG_IMMEDIATE = 0x0001,
        NOTE_TRIGGER = 0x01000000u,
        NOTE_SECONDS = 0x00000001u, NOTE_USECONDS = 0x00000002u,
        NOTE_NSECONDS = 0x00000004u, NOTE_ABSOLUTE = 0x00000008u,
    };
    typedef struct {
        uint64_t ident;
        int16_t filter;
        uint16_t flags;
        uint32_t fflags;
        int64_t data;
        uint64_t udata;
    } DarwinKevent32;
    typedef struct {
        uint64_t ident;
        int16_t filter;
        uint16_t flags;
        uint32_t fflags;
        int64_t data;
        uint64_t udata;
        uint64_t ext[2];
    } DarwinKevent64;
    _Static_assert(sizeof(DarwinKevent32) == 32 && sizeof(DarwinKevent64) == 48, "Darwin kevent ABI");

    DarwinAbiState *state = &task->process->darwin;
    const int kq = (int)args[0];
    const uint64_t changelist = args[1];
    const int nchanges = (int)args[2];
    const uint64_t eventlist = args[3];
    const int nevents = (int)args[4];
    const uint32_t kflags = is_64 ? (uint32_t)args[5] : 0;
    const uint64_t timeout_addr = is_64 ? args[6] : args[5];
    const size_t entry_size = is_64 ? sizeof(DarwinKevent64) : sizeof(DarwinKevent32);

    if (!(task->process->host ? task->process->host->events : NULL) || !(task->process->host ? task->process->host->events : NULL)->control || !(task->process->host ? task->process->host->events : NULL)->wait) return -LINUX_ENOSYS;
    if (!guest_fd_file((task->process->files ? task->process->files->table : NULL), kq)) return -LINUX_EBADF;
    if (nchanges < 0 || nevents < 0) return -LINUX_EINVAL;
    if ((nchanges && !changelist) || (nevents && !eventlist)) return -LINUX_EFAULT;

    int out_count = 0;
    for (int i = 0; i < nchanges; ++i) {
        DarwinKevent64 ev = {0};
        if (kevent_copy_in(task, changelist + (uint64_t)i * entry_size, &ev, entry_size))
            return -LINUX_EFAULT;
        int err = 0;
        if (ev.filter == EVFILT_READ || ev.filter == EVFILT_WRITE) {
            int fd = (int)ev.ident;
            const GuestFdEventOps *events = task->process->host->events;
            GuestFdTable *files = kernel_process_fds(task->process);
            const size_t cap = sizeof(state->kevents) / sizeof(state->kevents[0]);
            kernel_darwin_abi_lock(task->process);
            size_t slot = cap, free_slot = cap;
            for (size_t s = 0; s < cap; ++s) {
                if (!state->kevents[s].active) {
                    if (free_slot == cap) free_slot = s;
                } else if (state->kevents[s].kq == kq && state->kevents[s].ident == ev.ident &&
                           state->kevents[s].filter == ev.filter) {
                    slot = s;
                    break;
                }
            }
            if (!guest_fd_file(files, fd)) {
                err = LINUX_EBADF;
            } else if (ev.flags & EV_DELETE) {
                if (slot == cap) err = LINUX_ENOENT;
                else {
                    int64_t r = events->control(files, kq, GUEST_EVENT_DEL, fd, (GuestFdEvent){0});
                    if (r < 0) err = (int)-r;
                    if (!err || err == LINUX_ENOENT) state->kevents[slot].active = 0;
                }
            } else if (ev.flags & (EV_ADD | EV_ENABLE)) {
                if (slot == cap) slot = free_slot;
                if (slot == cap) err = LINUX_ENOMEM;
                else {
                    uint32_t eflags = (ev.filter == EVFILT_READ ? GUEST_EVENT_IN : GUEST_EVENT_OUT) | GUEST_EVENT_RDHUP;
                    if (ev.flags & EV_CLEAR) eflags |= GUEST_EVENT_EDGE;
                    if (ev.flags & (EV_ONESHOT | EV_DISPATCH)) eflags |= GUEST_EVENT_ONESHOT;
                    uint32_t generation = state->kevents[slot].fd_generation + 1;
                    GuestFdEvent event = {.flags = eflags, .data = ((uint64_t)generation << 32) | (slot + 1)};
                    int64_t r = events->control(files, kq, GUEST_EVENT_ADD, fd, event);
                    if (r == -LINUX_EEXIST) r = events->control(files, kq, GUEST_EVENT_MOD, fd, event);
                    if (r < 0) err = (int)-r;
                    else {
                        state->kevents[slot].kq = kq;
                        state->kevents[slot].filter = ev.filter;
                        state->kevents[slot].active = 1;
                        state->kevents[slot].flags = 0;
                        state->kevents[slot].ident = ev.ident;
                        state->kevents[slot].udata = ev.udata;
                        state->kevents[slot].fd_generation = generation;
                    }
                }
            } else if ((ev.flags & EV_DISABLE) && slot < cap) {
                (void)events->control(files, kq, GUEST_EVENT_DEL, fd, (GuestFdEvent){0});
                state->kevents[slot].flags |= EV_DISABLE;
            }
            kernel_darwin_abi_unlock(task->process);
        } else if (ev.filter == EVFILT_MACHPORT || ev.filter == EVFILT_USER ||
                   ev.filter == EVFILT_TIMER || ev.filter == EVFILT_PROC) {
            const size_t kevent_cap = sizeof(state->kevents) / sizeof(state->kevents[0]);
            kernel_darwin_abi_lock(task->process);
            size_t slot = kevent_cap, free_slot = kevent_cap;
            for (size_t s = 0; s < kevent_cap; ++s) {
                if (state->kevents[s].active && state->kevents[s].kq == kq &&
                    state->kevents[s].ident == ev.ident && state->kevents[s].filter == ev.filter) {
                    slot = s;
                    break;
                }
                if (!state->kevents[s].active && free_slot == kevent_cap) free_slot = s;
            }
            if (ev.flags & EV_DELETE) {
                if (slot < kevent_cap) kevent_remove(task->process, slot);
                else err = LINUX_ENOENT;
            } else {
                if (ev.flags & EV_ADD) {
                    if (ev.filter == EVFILT_MACHPORT) {
                        DarwinPort *p = darwin_port(state, (uint32_t)ev.ident);
                        if (!p || (p->kind != DARWIN_PORT_RECEIVE && p->kind != DARWIN_PORT_SET))
                            err = LINUX_ENOENT;
                    }
                    if (slot == kevent_cap) slot = free_slot;
                    if (!err && slot == kevent_cap) err = LINUX_ENOMEM;
                    if (!err && ev.filter == EVFILT_PROC) {
                        unsigned previous = state->kevents[slot].active ? state->kevents[slot].process_watch : 0;
                        int watch = kevent_watch_process(task, ev.ident, ev.fflags, previous);
                        if (watch < 0) err = -watch;
                        else {
                            state->kevents[slot].process_watch = (unsigned)watch;
                            ev.flags = (ev.flags & ~EV_RECEIPT) | EV_CLEAR;
                            darwin_kevent_wake_all(state, kq);
                        }
                    }
                    if (!err) {
                        state->kevents[slot].kq = kq;
                        state->kevents[slot].filter = ev.filter;
                        state->kevents[slot].active = 1;
                        state->kevents[slot].flags = (uint16_t)(ev.flags & ~(EV_ADD | EV_DELETE | EV_ENABLE));
                        state->kevents[slot].fflags = ev.fflags;
                        state->kevents[slot].ident = ev.ident;
                        state->kevents[slot].udata = ev.udata;
                        state->kevents[slot].ext[0] = ev.ext[0];
                        state->kevents[slot].ext[1] = ev.ext[1];
                        if (ev.filter == EVFILT_USER) {
                            state->kevents[slot].triggered = (ev.fflags & NOTE_TRIGGER) ? 1 : 0;
                            if (state->kevents[slot].triggered) darwin_kevent_wake_all(state, kq);
                        }
                        if (ev.filter == EVFILT_TIMER) {
                            int64_t mult = (ev.fflags & NOTE_SECONDS) ? 1000000000LL :
                                           (ev.fflags & NOTE_USECONDS) ? 1000LL :
                                           (ev.fflags & NOTE_NSECONDS) ? 1LL : 1000000LL;
                            int64_t val = ev.data > 0 ? ev.data : 0;
                            int64_t ns = (val > INT64_MAX / mult) ? INT64_MAX : val * mult;
                            int64_t now = kernel_clock_monotonic_ns();
                            state->kevents[slot].period_ns = ns;
                            state->kevents[slot].deadline_ns = (ev.fflags & NOTE_ABSOLUTE) ? ns :
                                (ns > INT64_MAX - now ? INT64_MAX : now + ns);
                            darwin_kevent_wake_all(state, kq);
                        }
                    }
                } else if (slot < kevent_cap) {
                    if (ev.flags & EV_ENABLE) {
                        state->kevents[slot].flags &= (uint16_t)~EV_DISABLE;
                        darwin_kevent_wake_all(state, kq);
                    }
                    if (ev.flags & EV_DISABLE) state->kevents[slot].flags |= EV_DISABLE;
                    if (ev.filter == EVFILT_USER && (ev.fflags & NOTE_TRIGGER)) {
                        state->kevents[slot].triggered = 1;
                        darwin_kevent_wake_all(state, kq);
                    }
                }
            }
            kernel_darwin_abi_unlock(task->process);
        } else if (ev.filter != EVFILT_VNODE && ev.filter != EVFILT_SIGNAL) {
            err = LINUX_EINVAL;
        }
        if ((ev.flags & EV_RECEIPT) || err) {
            if (nevents > 0 && out_count < nevents) {
                DarwinKevent64 receipt = {
                    .ident = ev.ident, .filter = ev.filter, .flags = EV_ERROR,
                    .data = err ? darwin_abi_errno(err) : 0, .udata = ev.udata,
                };
                if (darwin_copy_out_mm_read(task, eventlist + (uint64_t)out_count * entry_size, &receipt, entry_size))
                    return -LINUX_EFAULT;
                ++out_count;
            } else if (err) {
                return -err;
            }
        }
    }
    if (out_count > 0 || nevents == 0) return out_count;

    int64_t deadline_ns = -1;
    if (kflags & KEVENT_FLAG_IMMEDIATE) {
        deadline_ns = 0;
    } else if (timeout_addr) {
        struct { int64_t tv_sec, tv_nsec; } ts;
        if (kevent_copy_in(task, timeout_addr, &ts, sizeof(ts))) return -LINUX_EFAULT;
        if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000LL) return -LINUX_EINVAL;
        deadline_ns = (ts.tv_sec == 0 && ts.tv_nsec == 0) ? 0 :
                      kernel_clock_monotonic_ns() + ts.tv_sec * 1000000000LL + ts.tv_nsec;
    }

    size_t cap = (size_t)nevents > 64 ? 64 : (size_t)nevents;
    GuestFdEvent ready[64];
    DarwinKevent64 virt_out[64];
    const size_t kevent_cap = sizeof(state->kevents) / sizeof(state->kevents[0]);
    for (;;) {
        int has_virtual = 0, has_fd = 0;
        int64_t earliest_timer = -1;
        size_t virt_count = 0;
        int64_t now_ns = kernel_clock_monotonic_ns();
        kernel_darwin_abi_lock(task->process);
        for (size_t s = 0; s < kevent_cap; ++s) {
            if (!state->kevents[s].active || state->kevents[s].kq != kq ||
                (state->kevents[s].flags & EV_DISABLE)) continue;
            int16_t flt = state->kevents[s].filter;
            if (flt == EVFILT_MACHPORT || flt == EVFILT_USER || flt == EVFILT_TIMER || flt == EVFILT_PROC) has_virtual = 1;
            else has_fd = 1;
        }
        if (has_virtual) {
            kernel_darwin_poll_mach(task, darwin);
            for (size_t s = 0; s < kevent_cap && virt_count < cap; ++s) {
                if (!state->kevents[s].active || state->kevents[s].kq != kq ||
                    (state->kevents[s].flags & EV_DISABLE)) continue;
                int16_t flt = state->kevents[s].filter;
                if (flt == EVFILT_PROC) {
                    KernelProcessTable *table = kernel_cred_table(task->process);
                    unsigned watch = state->kevents[s].process_watch;
                    KernelProcessLifecycle pending;
                    if (!kernel_ptable_watch_ready(table, watch) ||
                        kernel_ptable_process_events(table, task->process->pid, watch, &pending)) continue;
                    DarwinKevent event = {.fflags = state->kevents[s].fflags, .flags = state->kevents[s].flags};
                    kernel_darwin_proc_event(&pending, &event);
                    if (pending.events)
                        virt_out[virt_count++] = (DarwinKevent64){
                            .ident = state->kevents[s].ident, .filter = EVFILT_PROC, .flags = event.flags,
                            .fflags = event.fflags, .data = event.data, .udata = state->kevents[s].udata,
                        };
                    if (pending.ended || (event.flags & EV_ONESHOT)) kevent_remove(task->process, s);
                    else {
                        kernel_ptable_ack_process_events(table, task->process->pid, watch, pending.revision);
                        if (event.flags & EV_DISPATCH) state->kevents[s].flags |= EV_DISABLE;
                    }
                } else if (flt == EVFILT_MACHPORT) {
                    DarwinPort *port = darwin_port(state, (uint32_t)state->kevents[s].ident);
                    DarwinPort *ready_p = (port && (port->kind == DARWIN_PORT_RECEIVE || port->kind == DARWIN_PORT_SET))
                                          ? darwin_mach_ready_port(state, port) : NULL;
                    if (ready_p) {
                        DarwinKevent64 out = {
                            .ident = state->kevents[s].ident, .filter = EVFILT_MACHPORT,
                            .flags = state->kevents[s].flags, .udata = state->kevents[s].udata,
                        };
                        if ((state->kevents[s].fflags & MACH_RECEIVE) &&
                            state->kevents[s].ext[0] && state->kevents[s].ext[1]) {
                            uint32_t msg_size = 0;
                            int rc = kernel_darwin_receive_message(task, darwin, ready_p,
                                        state->kevents[s].ext[0], (uint32_t)state->kevents[s].ext[1],
                                        state->kevents[s].fflags, &msg_size);
                            out.fflags = (uint32_t)rc;
                            out.data = (int64_t)msg_size;
                            out.ext[0] = state->kevents[s].ext[0];
                            out.ext[1] = msg_size;
                        } else {
                            out.data = (int64_t)ready_p->name;
                        }
                        if (state->kevents[s].flags & EV_ONESHOT) state->kevents[s].active = 0;
                        else if (state->kevents[s].flags & EV_DISPATCH) state->kevents[s].flags |= EV_DISABLE;
                        virt_out[virt_count++] = out;
                    }
                } else if (flt == EVFILT_USER) {
                    if (state->kevents[s].triggered) {
                        DarwinKevent64 out = {
                            .ident = state->kevents[s].ident, .filter = EVFILT_USER,
                            .flags = state->kevents[s].flags, .udata = state->kevents[s].udata,
                        };
                        state->kevents[s].triggered = 0;
                        if (state->kevents[s].flags & EV_ONESHOT) state->kevents[s].active = 0;
                        else if (state->kevents[s].flags & EV_DISPATCH) state->kevents[s].flags |= EV_DISABLE;
                        virt_out[virt_count++] = out;
                    }
                } else if (flt == EVFILT_TIMER) {
                    if (now_ns >= state->kevents[s].deadline_ns) {
                        DarwinKevent64 out = {
                            .ident = state->kevents[s].ident, .filter = EVFILT_TIMER,
                            .flags = state->kevents[s].flags, .data = 1, .udata = state->kevents[s].udata,
                        };
                        if (state->kevents[s].flags & EV_ONESHOT) {
                            state->kevents[s].active = 0;
                        } else {
                            if (state->kevents[s].flags & EV_DISPATCH) state->kevents[s].flags |= EV_DISABLE;
                            int64_t p = state->kevents[s].period_ns > 0 ? state->kevents[s].period_ns : 1000000LL;
                            state->kevents[s].deadline_ns = p > INT64_MAX - now_ns ? INT64_MAX : now_ns + p;
                        }
                        virt_out[virt_count++] = out;
                    } else if (earliest_timer < 0 || state->kevents[s].deadline_ns < earliest_timer) {
                        earliest_timer = state->kevents[s].deadline_ns;
                    }
                }
            }
        }
        if (virt_count > 0) {
            kernel_darwin_abi_unlock(task->process);
            for (size_t i = 0; i < virt_count; ++i) {
                if (darwin_copy_out_mm_read(task, eventlist + (uint64_t)i * entry_size, &virt_out[i], entry_size))
                    return -LINUX_EFAULT;
            }
            return (int64_t)virt_count;
        }
        if (has_virtual && !has_fd) {
            if (deadline_ns == 0 || (deadline_ns > 0 && kernel_clock_monotonic_ns() >= deadline_ns)) {
                kernel_darwin_abi_unlock(task->process);
                return 0;
            }
            if (atomic_load_explicit(&task->process->freezing, memory_order_acquire) || task->exiting) {
                kernel_darwin_abi_unlock(task->process);
                return -LINUX_EINTR;
            }
            int64_t sleep_at = deadline_ns;
            if (earliest_timer >= 0 && (sleep_at < 0 || earliest_timer < sleep_at)) sleep_at = earliest_timer;
            KernelThreadBlocker blocker;
            kernel_blocker_init(&blocker);
            DarwinKeventWait kwait = {.next = state->kevent_waiters, .kq = kq, .blocker = &blocker};
            state->kevent_waiters = &kwait;
            kernel_darwin_abi_unlock(task->process);
            int woke = kernel_blocker_wait_interruptible(&blocker, sleep_at);
            kernel_darwin_abi_lock(task->process);
            kevent_unlink_wait(state, &kwait);
            kernel_darwin_abi_unlock(task->process);
            kernel_blocker_destroy(&blocker);
            if (woke && woke != -LINUX_ETIMEDOUT) return -LINUX_EINTR;
            continue;
        }
        kernel_darwin_abi_unlock(task->process);
        int64_t slice_deadline = deadline_ns;
        if (has_virtual && deadline_ns != 0) {
            int64_t poll_at = now_ns + 100000000LL; // 100ms mixed FD+virtual fallback
            if (earliest_timer >= 0 && earliest_timer < poll_at) poll_at = earliest_timer;
            if (slice_deadline < 0 || poll_at < slice_deadline) slice_deadline = poll_at;
        }
        const GuestFdEventOps *events = task->process->host ? task->process->host->events : NULL;
        GuestFdTable *fd_table = task->process->files ? task->process->files->table : NULL;
        if (!events || !events->wait || !fd_table || task->exiting) return -LINUX_EINTR;
        int64_t n = events->wait(fd_table, kq, ready, cap, slice_deadline);
        if (n < 0) return n;
        if (n > 0) {
            size_t delivered = 0;
            for (int64_t i = 0; i < n; ++i) {
                // The queue was unlocked during wait. A close or re-registration
                // may have retired this event, even if the slot is active again.
                uint32_t slot = (uint32_t)ready[i].data - 1;
                uint32_t generation = (uint32_t)(ready[i].data >> 32);
                if (slot >= kevent_cap) continue;
                kernel_darwin_abi_lock(task->process);
                int16_t filter = state->kevents[slot].filter;
                if (!state->kevents[slot].active || state->kevents[slot].kq != kq ||
                    (state->kevents[slot].flags & EV_DISABLE) ||
                    (filter != EVFILT_READ && filter != EVFILT_WRITE) ||
                    state->kevents[slot].fd_generation != generation) {
                    kernel_darwin_abi_unlock(task->process);
                    continue;
                }
                DarwinKevent64 out = {.ident = state->kevents[slot].ident, .filter = filter,
                                      .udata = state->kevents[slot].udata};
                kernel_darwin_abi_unlock(task->process);
                if (ready[i].flags & (GUEST_EVENT_HUP | GUEST_EVENT_RDHUP)) out.flags |= EV_EOF;
                if (darwin_copy_out_mm_read(task, eventlist + delivered * entry_size, &out, entry_size))
                    return -LINUX_EFAULT;
                ++delivered;
            }
            if (delivered) return (int64_t)delivered;
            if (deadline_ns < 0 || kernel_clock_monotonic_ns() < deadline_ns) continue;
        }
        if (!has_virtual || deadline_ns == 0 || (deadline_ns > 0 && kernel_clock_monotonic_ns() >= deadline_ns))
            return 0;
    }
}

// Darwin run loops poll a kqueue descriptor before draining it with kevent.
// Descriptor filters already participate through epoll. Process exit and
// user notifications live in the ABI state and must remain pending here.
typedef struct {
    KernelProcess *process;
    DarwinKeventWait wait;
} DarwinPoll;

static size_t darwin_poll_scan(void *context, GuestPollFd *fds, size_t count, KernelThreadBlocker *blocker) {
    enum { EV_DISABLE = 0x0008, EVFILT_USER = -10 };
    DarwinPoll *poll = context;
    KernelProcess *process = poll->process;
    DarwinAbiState *state = &process->darwin;
    size_t added = 0;
    kernel_darwin_abi_lock(process);
    for (size_t s = 0; s < sizeof(state->kevents) / sizeof(state->kevents[0]); ++s) {
        if (!state->kevents[s].active || (state->kevents[s].flags & EV_DISABLE)) continue;
        if (state->kevents[s].filter == DARWIN_EVFILT_PROC) {
            KernelProcessTable *table = kernel_cred_table(process);
            unsigned watch = state->kevents[s].process_watch;
            KernelProcessLifecycle pending;
            if (!kernel_ptable_watch_ready(table, watch) ||
                kernel_ptable_process_events(table, process->pid, watch, &pending) || !pending.events) continue;
        } else if (state->kevents[s].filter != EVFILT_USER || !state->kevents[s].triggered) continue;
        for (size_t i = 0; i < count; ++i) {
            if (fds[i].fd != state->kevents[s].kq || fds[i].fd < 0) continue;
            uint16_t events = fds[i].events & (GUEST_EVENT_IN | GUEST_EVENT_RDNORM);
            if (!events || (fds[i].revents & 0x20 /* POLLNVAL */)) continue;
            if (!fds[i].revents) ++added;
            fds[i].revents |= events;
        }
    }
    if (blocker) {
        poll->wait = (DarwinKeventWait){.next = state->kevent_waiters, .fds = fds, .count = count,
                                       .blocker = blocker};
        state->kevent_waiters = &poll->wait;
    }
    kernel_darwin_abi_unlock(process);
    return added;
}

static void darwin_poll_disarm(void *context) {
    DarwinPoll *poll = context;
    kernel_darwin_abi_lock(poll->process);
    kevent_unlink_wait(&poll->process->darwin, &poll->wait);
    kernel_darwin_abi_unlock(poll->process);
}

static int64_t darwin_poll_files(KernelTask *task, GuestPollFd *fds, size_t count, int64_t *remaining) {
    const GuestFdEventOps *events = task->process->host->events;
    GuestFdTable *files = kernel_process_fds(task->process);
    if (!count || !events->poll_with) return events->poll(files, fds, count, remaining);
    DarwinPoll poll = {.process = task->process};
    GuestPollSource source = {.context = &poll, .scan = darwin_poll_scan, .disarm = darwin_poll_disarm};
    return events->poll_with(files, fds, count, remaining, &source);
}

static int64_t darwin_poll(KernelTask *task, const uint64_t args[8]) {
    const GuestMemory *memory = task->process->memory;
    const uint64_t addr = args[0];
    const uint32_t nfds = (uint32_t)args[1];
    const int timeout_ms = (int)args[2];
    if (!(task->process->host ? task->process->host->events : NULL) || !(task->process->host ? task->process->host->events : NULL)->poll) return -LINUX_ENOSYS;
    if (nfds > 4096) return -LINUX_EINVAL;
    if (nfds && !addr) return -LINUX_EFAULT;
    GuestPollFd stack_fds[64];
    GuestPollFd *fds = nfds <= 64 ? stack_fds : malloc((size_t)nfds * sizeof(GuestPollFd));
    if (!fds) return -LINUX_ENOMEM;
    int64_t ret = 0;
    if (nfds && guest_copy_in(memory, addr, fds, (size_t)nfds * sizeof(GuestPollFd))) {
        ret = -LINUX_EFAULT;
    } else {
        int64_t rem = timeout_ms < 0 ? -1 : (int64_t)timeout_ms * 1000000LL;
        ret = darwin_poll_files(task, fds, nfds, &rem);
        if (ret >= 0 && nfds && guest_copy_out(memory, addr, fds, (size_t)nfds * sizeof(GuestPollFd)))
            ret = -LINUX_EFAULT;
    }
    if (fds != stack_fds) free(fds);
    return ret;
}

// Shadow supplies the guest registers at the return safe point, not during
// dispatch. Keep the temporary mask until then so a signal that interrupted
// the wait can actually run, with the original mask in its return frame.
static void darwin_wait_mask_end(KernelTask *task, int64_t result) {
    if (result == -LINUX_EINTR && kernel_signal_delivers(task->process)) return;
    kernel_signal_wait_mask_end(task, result);
}

static int64_t darwin_select(KernelTask *task, const uint64_t args[8], int is_pselect) {
    const GuestMemory *memory = task->process->memory;
    const int nfds = (int)args[0];
    const uint64_t raddr = args[1], waddr = args[2], eaddr = args[3], taddr = args[4];
    const uint64_t sigaddr = is_pselect ? args[5] : 0;
    if (!(task->process->host ? task->process->host->events : NULL) || !(task->process->host ? task->process->host->events : NULL)->poll) return -LINUX_ENOSYS;
    if (nfds < 0 || nfds > 1024) return -LINUX_EINVAL;
    const size_t bytes = ((size_t)nfds + 7u) / 8u;
    uint8_t rbits[128] = {0}, wbits[128] = {0}, ebits[128] = {0};
    if (bytes) {
        if ((raddr && guest_copy_in(memory, raddr, rbits, bytes)) ||
            (waddr && guest_copy_in(memory, waddr, wbits, bytes)) ||
            (eaddr && guest_copy_in(memory, eaddr, ebits, bytes)))
            return -LINUX_EFAULT;
    }
    int64_t rem = -1;
    if (taddr) {
        if (is_pselect) {
            struct { int64_t sec, nsec; } ts;
            if (guest_copy_in(memory, taddr, &ts, sizeof(ts))) return -LINUX_EFAULT;
            if (ts.sec < 0 || ts.nsec < 0 || ts.nsec >= 1000000000LL) return -LINUX_EINVAL;
            rem = ts.sec * 1000000000LL + ts.nsec;
        } else {
            struct { int64_t sec; int32_t usec; int32_t pad; } tv;
            if (guest_copy_in(memory, taddr, &tv, sizeof(tv))) return -LINUX_EFAULT;
            if (tv.sec < 0 || tv.usec < 0 || tv.usec >= 1000000) return -LINUX_EINVAL;
            rem = tv.sec * 1000000000LL + (int64_t)tv.usec * 1000LL;
        }
    }
    if (sigaddr) {
        uint32_t dmask = 0;
        if (guest_copy_in(memory, sigaddr, &dmask, sizeof(dmask))) return -LINUX_EFAULT;
        kernel_signal_wait_mask_begin(task, kernel_darwin_signal_mask(dmask, 0));
    }
    GuestPollFd fds[1024];
    size_t count = 0;
    for (int fd = 0; fd < nfds; ++fd) {
        uint16_t ev = 0;
        if (raddr && (rbits[fd / 8] & (1u << (fd % 8)))) ev |= GUEST_EVENT_IN | GUEST_EVENT_RDNORM;
        if (waddr && (wbits[fd / 8] & (1u << (fd % 8)))) ev |= GUEST_EVENT_OUT | GUEST_EVENT_WRNORM;
        if (eaddr && (ebits[fd / 8] & (1u << (fd % 8)))) ev |= GUEST_EVENT_PRI;
        if (ev) fds[count++] = (GuestPollFd){.fd = fd, .events = ev};
    }
    int64_t ret = darwin_poll_files(task, fds, count, &rem);
    if (sigaddr) darwin_wait_mask_end(task, ret);
    if (ret < 0) return ret;
    memset(rbits, 0, bytes);
    memset(wbits, 0, bytes);
    memset(ebits, 0, bytes);
    int64_t total = 0;
    for (size_t i = 0; i < count; ++i) {
        uint16_t rev = fds[i].revents;
        if (rev & 0x0020) return -LINUX_EBADF; // POLLNVAL
        int fd = fds[i].fd;
        if (raddr && (fds[i].events & GUEST_EVENT_IN) && (rev & (GUEST_EVENT_IN | GUEST_EVENT_RDNORM | GUEST_EVENT_HUP | GUEST_EVENT_ERR))) {
            rbits[fd / 8] |= (uint8_t)(1u << (fd % 8));
            ++total;
        }
        if (waddr && (fds[i].events & GUEST_EVENT_OUT) && (rev & (GUEST_EVENT_OUT | GUEST_EVENT_WRNORM | GUEST_EVENT_ERR))) {
            wbits[fd / 8] |= (uint8_t)(1u << (fd % 8));
            ++total;
        }
        if (eaddr && (fds[i].events & GUEST_EVENT_PRI) && (rev & GUEST_EVENT_PRI)) {
            ebits[fd / 8] |= (uint8_t)(1u << (fd % 8));
            ++total;
        }
    }
    if (bytes) {
        if ((raddr && guest_copy_out(memory, raddr, rbits, bytes)) ||
            (waddr && guest_copy_out(memory, waddr, wbits, bytes)) ||
            (eaddr && guest_copy_out(memory, eaddr, ebits, bytes)))
            return -LINUX_EFAULT;
    }
    return total;
}

static int darwin_sock_domain(int domain) {
    if (domain == 30) return 10; // Darwin AF_INET6 -> Linux AF_INET6
    return domain;
}

static int linux_sock_domain(int domain) {
    if (domain == 10) return 30; // Linux AF_INET6 -> Darwin AF_INET6
    return domain;
}

static int darwin_sock_flags(int flags) {
    int out = 0;
    if (flags & 0x0001) out |= 0x0001; // MSG_OOB
    if (flags & 0x0002) out |= 0x0002; // MSG_PEEK
    if (flags & 0x0004) out |= 0x0004; // MSG_DONTROUTE
    if (flags & 0x0008) out |= 0x0080; // MSG_EOR
    if (flags & 0x0010) out |= 0x0020; // MSG_TRUNC
    if (flags & 0x0020) out |= 0x0008; // MSG_CTRUNC
    if (flags & 0x0040) out |= 0x0100; // MSG_WAITALL
    if (flags & 0x0080) out |= 0x0040; // MSG_DONTWAIT
    return out;
}

static int darwin_sockaddr_to_linux(uint8_t *buf, size_t len) {
    if (len < 2) return -LINUX_EINVAL;
    uint16_t fam = (uint16_t)darwin_sock_domain(buf[1]);
    memcpy(buf, &fam, 2);
    return 0;
}

static void linux_sockaddr_to_darwin(uint8_t *buf, size_t len) {
    if (len < 2) return;
    uint16_t fam = 0;
    memcpy(&fam, buf, 2);
    buf[0] = (uint8_t)(len > 255 ? 255 : len);
    buf[1] = (uint8_t)linux_sock_domain(fam);
}

static int64_t darwin_socket_call(KernelTask *task, int64_t number, const uint64_t args[8]) {
    const GuestMemory *memory = task->process->memory;
    GuestSyscall call = {0};
    memcpy(call.args, args, sizeof(call.args));
    switch (number) {
    case 97: // socket
        call.number = 198;
        if ((int)args[0] == 32 /* PF_SYSTEM */ && (int)args[2] == 1 /* SYSPROTO_EVENT */) {
            call.args[0] = 16; // LINUX_AF_NETLINK
            call.args[1] = 3;  // SOCK_RAW
            call.args[2] = 15; // LINUX_NETLINK_KOBJECT_UEVENT
            return kernel_darwin_linux_syscall(task, &call).value;
        }
        if ((int)args[0] == 17 /* PF_ROUTE */) {
            call.args[0] = 16; // LINUX_AF_NETLINK
            call.args[1] = 3;  // SOCK_RAW
            call.args[2] = 0;  // LINUX_NETLINK_ROUTE
            return kernel_darwin_linux_syscall(task, &call).value;
        }
        call.args[0] = (uint64_t)(int64_t)darwin_sock_domain((int)args[0]);
        return kernel_darwin_linux_syscall(task, &call).value;
    case 135: // socketpair
        call.number = 199;
        call.args[0] = (uint64_t)(int64_t)darwin_sock_domain((int)args[0]);
        return kernel_darwin_linux_syscall(task, &call).value;
    case 106: // listen
        call.number = 201;
        return kernel_darwin_linux_syscall(task, &call).value;
    case 134: // shutdown
        call.number = 210;
        return kernel_darwin_linux_syscall(task, &call).value;
    case 105: case 118: { // setsockopt, getsockopt
        int level = (int)args[1], opt = (int)args[2];
        if (level == 0xffff) { // Darwin SOL_SOCKET -> Linux SOL_SOCKET (1)
            level = 1;
            switch (opt) {
            case 0x0001: opt = 1; break;  // SO_DEBUG
            case 0x0004: opt = 2; break;  // SO_REUSEADDR
            case 0x0008: opt = 9; break;  // SO_KEEPALIVE
            case 0x0010: opt = 5; break;  // SO_DONTROUTE
            case 0x0020: opt = 6; break;  // SO_BROADCAST
            case 0x0080: opt = 13; break; // SO_LINGER
            case 0x0100: opt = 10; break; // SO_OOBINLINE
            case 0x0200: opt = 15; break; // SO_REUSEPORT
            case 0x1001: opt = 7; break;  // SO_SNDBUF
            case 0x1002: opt = 8; break;  // SO_RCVBUF
            case 0x1003: opt = 19; break; // SO_SNDLOWAT
            case 0x1004: opt = 18; break; // SO_RCVLOWAT
            case 0x1005: opt = 21; break; // SO_SNDTIMEO
            case 0x1006: opt = 20; break; // SO_RCVTIMEO
            case 0x1007: opt = 4; break;  // SO_ERROR
            case 0x1008: opt = 3; break;  // SO_TYPE
            case 0x1100: case 0x1101: { // SO_DEFUNCTOK, SO_ISDEFUNCT
                if (number == 105) return 0; // setsockopt
                uint32_t len = 0;
                if (guest_copy_in(memory, args[4], &len, sizeof(len))) return -LINUX_EFAULT;
                int32_t val = opt == 0x1100 ? 1 : 0;
                uint32_t out_len = len < sizeof(val) ? len : (uint32_t)sizeof(val);
                if (out_len && guest_copy_out(memory, args[3], &val, out_len)) return -LINUX_EFAULT;
                if (guest_copy_out(memory, args[4], &out_len, sizeof(out_len))) return -LINUX_EFAULT;
                return 0;
            }
            case 0x1022: { // SO_NOSIGPIPE
                GuestFdTable *table = task->process->files ? task->process->files->table : NULL;
                GuestFileDescription *fd_desc = table ? guest_fd_file(table, (int)args[0]) : NULL;
                if (!fd_desc) return -LINUX_EBADF;
                if (number == 105) { // setsockopt
                    int32_t val = 0;
                    if (args[4] < sizeof(val)) return -LINUX_EINVAL;
                    if (guest_copy_in(memory, args[3], &val, sizeof(val))) return -LINUX_EFAULT;
                    guest_file_set_nosigpipe(fd_desc, val != 0);
                    return 0;
                } else { // getsockopt
                    uint32_t len = 0;
                    if (guest_copy_in(memory, args[4], &len, sizeof(len))) return -LINUX_EFAULT;
                    int32_t val = guest_file_nosigpipe(fd_desc) ? 1 : 0;
                    uint32_t out_len = len < sizeof(val) ? len : (uint32_t)sizeof(val);
                    if (out_len && guest_copy_out(memory, args[3], &val, out_len)) return -LINUX_EFAULT;
                    return guest_copy_out(memory, args[4], &out_len, sizeof(out_len)) ? -LINUX_EFAULT : 0;
                }
            }
            default: return -LINUX_ENOPROTOOPT;
            }
        }
        call.number = number == 105 ? 208 : 209;
        call.args[1] = (uint64_t)(int64_t)level;
        call.args[2] = (uint64_t)(int64_t)opt;
        return kernel_darwin_linux_syscall(task, &call).value;
    }
    case 104: case 98: case 409: case 133: case 413: { // bind, connect[_nocancel], sendto[_nocancel]
        int is_sendto = number == 133 || number == 413;
        uint64_t addr_arg = is_sendto ? args[4] : args[1];
        uint32_t addr_len = is_sendto ? (uint32_t)args[5] : (uint32_t)args[2];
        int unix_dgram_noblock = 0;
        if (is_sendto) {
            call.args[3] = (uint64_t)(int64_t)darwin_sock_flags((int)args[3]);
            // On XNU, AF_UNIX SOCK_DGRAM sendto() never blocks on a full peer buffer (e.g. /var/run/syslog);
            // it immediately returns ENOBUFS instead of parking the sender (which can self-deadlock launchd).
            if (task->process->files && task->process->files->table) {
                GuestFileDescription *fd_desc = guest_fd_file(task->process->files->table, (int)args[0]);
                if (fd_desc && guest_file_nosigpipe(fd_desc))
                    call.args[3] |= 0x4000u; // LINUX_MSG_NOSIGNAL
                if (!(call.args[3] & 0x40u) && fd_desc && kernel_unix_is_dgram(guest_file_resource(fd_desc))) {
                    call.args[3] |= 0x40u; // LINUX_MSG_DONTWAIT
                    unix_dgram_noblock = 1;
                }
            }
        }
        call.number = number == 104 ? 200 : is_sendto ? 206 : 203;
        if (!addr_arg || !addr_len) {
            int64_t ret = kernel_darwin_linux_syscall(task, &call).value;
            return (unix_dgram_noblock && ret == -LINUX_EAGAIN) ? -LINUX_ENOBUFS : ret;
        }
        if (addr_len > 256) return -LINUX_EINVAL;
        uint8_t buf[256];
        if (guest_copy_in(memory, addr_arg, buf, addr_len)) return -LINUX_EFAULT;
        int err = darwin_sockaddr_to_linux(buf, addr_len);
        if (err) return err;
        GuestSyscall map = {.number = 222, .args = {0, 4096, 3, 2 | LINUX_MAP_ANONYMOUS, UINT64_MAX, 0}};
        int64_t scratch = kernel_darwin_linux_syscall(task, &map).value;
        if (scratch < 0) return scratch;
        int64_t ret = guest_copy_out(memory, (uint64_t)scratch, buf, addr_len) ? -LINUX_EFAULT : 0;
        if (!ret) {
            if (is_sendto) call.args[4] = (uint64_t)scratch;
            else call.args[1] = (uint64_t)scratch;
            ret = kernel_darwin_linux_syscall(task, &call).value;
        }
        darwin_mach_unmap(task, (uint64_t)scratch, 4096);
        return (unix_dgram_noblock && ret == -LINUX_EAGAIN) ? -LINUX_ENOBUFS : ret;
    }
    case 30: case 404: case 31: case 32: case 29: case 403: { // accept[_nocancel], getpeername, getsockname, recvfrom[_nocancel]
        int is_recv = number == 29 || number == 403;
        uint64_t addr_arg = is_recv ? args[4] : args[1];
        uint64_t len_arg = is_recv ? args[5] : args[2];
        if (is_recv) call.args[3] = (uint64_t)(int64_t)darwin_sock_flags((int)args[3]);
        call.number = (number == 30 || number == 404) ? 202 : number == 31 ? 205 : number == 32 ? 204 : 207;
        int64_t ret = kernel_darwin_linux_syscall(task, &call).value;
        if (ret >= 0 && addr_arg && len_arg) {
            uint32_t out_len = 0;
            if (!guest_copy_in(memory, len_arg, &out_len, sizeof(out_len)) && out_len >= 2 && out_len <= 256) {
                uint8_t buf[256];
                if (!guest_copy_in(memory, addr_arg, buf, out_len)) {
                    linux_sockaddr_to_darwin(buf, out_len);
                    (void)guest_copy_out(memory, addr_arg, buf, out_len);
                }
            }
        }
        return ret;
    }
    case 27: case 401: case 28: case 402: { // recvmsg[_nocancel], sendmsg[_nocancel]
        typedef struct {
            uint64_t name;
            uint32_t namelen, pad0;
            uint64_t iov;
            int32_t iovlen, pad1;
            uint64_t control;
            uint32_t controllen;
            int32_t flags;
        } DarwinMsghdr;
        typedef struct {
            uint64_t name;
            uint32_t namelen, pad0;
            uint64_t iov, iovlen, control, controllen;
            uint32_t flags, pad1;
        } LinuxMsghdr;
        _Static_assert(sizeof(DarwinMsghdr) == 48 && sizeof(LinuxMsghdr) == 56, "msghdr ABI");
        int is_send = number == 28 || number == 402;
        if (is_send && task->process->files && task->process->files->table) {
            GuestFileDescription *fd_desc = guest_fd_file(task->process->files->table, (int)args[0]);
            if (fd_desc && guest_file_nosigpipe(fd_desc)) call.args[2] |= 0x4000u; // LINUX_MSG_NOSIGNAL
        }
        DarwinMsghdr dm;
        if (guest_copy_in(memory, args[1], &dm, sizeof(dm))) return -LINUX_EFAULT;
        if (dm.iovlen < 0) return -LINUX_EINVAL;
        GuestSyscall map = {.number = 222, .args = {0, 4096, 3, 2 | LINUX_MAP_ANONYMOUS, UINT64_MAX, 0}};
        int64_t scratch = kernel_darwin_linux_syscall(task, &map).value;
        if (scratch < 0) return scratch;
        LinuxMsghdr lm = {
            .name = dm.name, .namelen = dm.namelen,
            .iov = dm.iov, .iovlen = (uint64_t)(uint32_t)dm.iovlen,
            .control = 0, .controllen = 0,
            .flags = (uint32_t)darwin_sock_flags(dm.flags),
        };
        enum { SCRATCH_CMSG_OFF = 320, SCRATCH_CMSG_CAP = 4096 - SCRATCH_CMSG_OFF };
        int64_t ret = 0;
        if (is_send && dm.name && dm.namelen >= 2 && dm.namelen <= 256) {
            uint8_t sbuf[256];
            if (guest_copy_in(memory, dm.name, sbuf, dm.namelen)) ret = -LINUX_EFAULT;
            else ret = darwin_sockaddr_to_linux(sbuf, dm.namelen);
            if (!ret) {
                lm.name = (uint64_t)scratch + 64;
                if (guest_copy_out(memory, lm.name, sbuf, dm.namelen)) ret = -LINUX_EFAULT;
            }
        }
        if (!ret && is_send && dm.control && dm.controllen) {
            if (dm.controllen > SCRATCH_CMSG_CAP) {
                ret = -LINUX_EINVAL;
            } else {
                uint8_t dbuf[SCRATCH_CMSG_CAP], lbuf[SCRATCH_CMSG_CAP];
                if (guest_copy_in(memory, dm.control, dbuf, dm.controllen)) {
                    ret = -LINUX_EFAULT;
                } else {
                    size_t dpos = 0, lpos = 0;
                    while (dpos + 12 <= dm.controllen) {
                        uint32_t dlen;
                        int32_t dlevel, dtype;
                        memcpy(&dlen, dbuf + dpos, 4);
                        memcpy(&dlevel, dbuf + dpos + 4, 4);
                        memcpy(&dtype, dbuf + dpos + 8, 4);
                        if (dlen < 12 || dlen > dm.controllen - dpos) { ret = -LINUX_EINVAL; break; }
                        size_t payload = (size_t)dlen - 12;
                        size_t lentry = 16 + payload;
                        size_t laligned = (lentry + 7u) & ~(size_t)7u;
                        if (lpos + laligned > sizeof(lbuf)) { ret = -LINUX_EINVAL; break; }
                        uint64_t llen = (uint64_t)lentry;
                        int32_t llevel = dlevel == 0xffff ? 1 : dlevel;
                        memset(lbuf + lpos, 0, laligned);
                        memcpy(lbuf + lpos, &llen, 8);
                        memcpy(lbuf + lpos + 8, &llevel, 4);
                        memcpy(lbuf + lpos + 12, &dtype, 4);
                        if (payload) memcpy(lbuf + lpos + 16, dbuf + dpos + 12, payload);
                        lpos += laligned;
                        size_t daligned = ((size_t)dlen + 3u) & ~(size_t)3u;
                        if (daligned > dm.controllen - dpos) break;
                        dpos += daligned;
                    }
                    if (!ret && lpos) {
                        lm.control = (uint64_t)scratch + SCRATCH_CMSG_OFF;
                        lm.controllen = lpos;
                        if (guest_copy_out(memory, lm.control, lbuf, lpos)) ret = -LINUX_EFAULT;
                    }
                }
            }
        } else if (!ret && !is_send && dm.control && dm.controllen) {
            lm.control = (uint64_t)scratch + SCRATCH_CMSG_OFF;
            size_t lcap = (size_t)dm.controllen + 64;
            if (lcap > SCRATCH_CMSG_CAP) lcap = SCRATCH_CMSG_CAP;
            lm.controllen = lcap;
        }
        if (!ret && guest_copy_out(memory, (uint64_t)scratch, &lm, sizeof(lm))) ret = -LINUX_EFAULT;
        if (!ret) {
            call.number = is_send ? 211 : 212;
            call.args[1] = (uint64_t)scratch;
            call.args[2] = (uint64_t)(int64_t)darwin_sock_flags((int)args[2]);
            ret = kernel_darwin_linux_syscall(task, &call).value;
            if (!is_send && ret >= 0 && !guest_copy_in(memory, (uint64_t)scratch, &lm, sizeof(lm))) {
                uint32_t dcap = dm.controllen;
                dm.namelen = lm.namelen;
                dm.controllen = 0;
                dm.flags = 0;
                if (lm.flags & 0x0020) dm.flags |= 0x0010; // MSG_TRUNC
                if (lm.flags & 0x0008) dm.flags |= 0x0020; // MSG_CTRUNC
                if (dm.control && dcap && lm.controllen) {
                    size_t lbytes = lm.controllen > SCRATCH_CMSG_CAP ? SCRATCH_CMSG_CAP : (size_t)lm.controllen;
                    uint8_t lbuf[SCRATCH_CMSG_CAP], dbuf[SCRATCH_CMSG_CAP];
                    if (!guest_copy_in(memory, lm.control, lbuf, lbytes)) {
                        size_t lpos = 0, dpos = 0;
                        size_t dlimit = dcap > sizeof(dbuf) ? sizeof(dbuf) : (size_t)dcap;
                        while (lpos + 16 <= lbytes) {
                            uint64_t llen;
                            int32_t llevel, ltype;
                            memcpy(&llen, lbuf + lpos, 8);
                            memcpy(&llevel, lbuf + lpos + 8, 4);
                            memcpy(&ltype, lbuf + lpos + 12, 4);
                            if (llen < 16 || llen > lbytes - lpos) break;
                            size_t payload = (size_t)llen - 16;
                            size_t dentry = 12 + payload;
                            size_t daligned = (dentry + 3u) & ~(size_t)3u;
                            if (dpos + dentry > dlimit) { dm.flags |= 0x0020; break; } // MSG_CTRUNC
                            uint32_t dlen = (uint32_t)dentry;
                            int32_t dlevel = llevel == 1 ? 0xffff : llevel;
                            size_t clear_len = dpos + daligned <= dlimit ? daligned : dentry;
                            memset(dbuf + dpos, 0, clear_len);
                            memcpy(dbuf + dpos, &dlen, 4);
                            memcpy(dbuf + dpos + 4, &dlevel, 4);
                            memcpy(dbuf + dpos + 8, &ltype, 4);
                            if (payload) memcpy(dbuf + dpos + 12, lbuf + lpos + 16, payload);
                            dpos += clear_len;
                            size_t laligned = ((size_t)llen + 7u) & ~(size_t)7u;
                            if (laligned > lbytes - lpos) break;
                            lpos += laligned;
                        }
                        if (dpos && !guest_copy_out(memory, dm.control, dbuf, dpos))
                            dm.controllen = (uint32_t)dpos;
                    }
                }
                if (dm.name && dm.namelen >= 2 && dm.namelen <= 256) {
                    uint8_t sbuf[256];
                    if (!guest_copy_in(memory, dm.name, sbuf, dm.namelen)) {
                        linux_sockaddr_to_darwin(sbuf, dm.namelen);
                        (void)guest_copy_out(memory, dm.name, sbuf, dm.namelen);
                    }
                }
                (void)guest_copy_out(memory, args[1], &dm, sizeof(dm));
            }
        }
        darwin_mach_unmap(task, (uint64_t)scratch, 4096);
        return ret;
    }
    default: return -LINUX_ENOSYS;
    }
}

static void darwin_abi_lock_ensure(DarwinAbiState *state) {
    if (!state->abi_lock_ready) {
        kernel_mutex_init_fair(&state->abi_lock);
        state->abi_lock_ready = 1;
    }
}

void kernel_darwin_abi_init(KernelProcess *process) {
    DarwinAbiState *state = &process->darwin;
    if (!state->abi_lock_ready) {
        kernel_mutex_init_fair(&state->abi_lock);
        state->abi_lock_ready = 1;
    }
}

void kernel_darwin_abi_lock(KernelProcess *process) {
    DarwinAbiState *state = &process->darwin;
    darwin_abi_lock_ensure(state);
    kernel_mutex_lock(&state->abi_lock);
    if (kernel_current && kernel_current->process == process) kernel_current->darwin.abi_lock_held = 1;
}

static inline void darwin_abi_unlock_raw(KernelProcess *process, DarwinAbiState *state) {
    if (state->workqueue.opened &&
        atomic_load_explicit(&state->workqueue.signal_pending_bits, memory_order_relaxed))
        kernel_darwin_workqueue_flush_signals(process);
    kernel_mutex_unlock(&state->abi_lock);
    if (state->workqueue.opened) {
        atomic_thread_fence(memory_order_seq_cst);
        if (atomic_load_explicit(&state->workqueue.signal_pending_bits, memory_order_acquire) &&
            kernel_mutex_trylock(&state->abi_lock)) {
            kernel_darwin_workqueue_flush_signals(process);
            kernel_mutex_unlock(&state->abi_lock);
        }
    }
}

void kernel_darwin_abi_unlock(KernelProcess *process) {
    DarwinAbiState *state = &process->darwin;
    if (kernel_current && kernel_current->process == process) kernel_current->darwin.abi_lock_held = 0;
    if (state->abi_lock_ready) darwin_abi_unlock_raw(process, state);
}

void kernel_darwin_wait_unlock(KernelTask *task, const DarwinHost *darwin) {
    if (task->record.log) record_step(task, REC_BLOCK, 0);
    DarwinAbiState *state = &task->process->darwin;
    if (task->darwin.abi_lock_held && state->abi_lock_ready) {
        darwin_abi_unlock_raw(task->process, state);
    }
    if (darwin && darwin->unlock_before_wait) darwin->unlock_before_wait();
}

void kernel_darwin_wait_lock(KernelTask *task, const DarwinHost *darwin) {
    if (darwin && darwin->lock_after_wait) darwin->lock_after_wait();
    if (task->record.log) record_step(task, REC_UNBLOCK, 0);
    DarwinAbiState *state = &task->process->darwin;
    if (task->darwin.abi_lock_held && state->abi_lock_ready) {
        kernel_mutex_lock(&state->abi_lock);
    }
}

GuestSyscallResult kernel_darwin_linux_syscall(KernelTask *task, const GuestSyscall *call) {
    DarwinAbiState *state = &task->process->darwin;
    int relock = task->darwin.abi_lock_held && state->abi_lock_ready;
    if (relock) {
        task->darwin.abi_lock_held = 0;
        darwin_abi_unlock_raw(task->process, state);
    }
    GuestSyscallResult r = linux_aarch64_syscall(task, call);
    kernel_lock_release(task);
    if (relock) {
        darwin_abi_lock_ensure(state);
        kernel_mutex_lock(&state->abi_lock);
        task->darwin.abi_lock_held = 1;
    }
    return r;
}

// Opt-in locking: only syscalls that touch process->darwin mutable state (Mach IPC,
// workqueue, psynch/ulock, shared_region, audit_session, sandbox, work_interval) acquire
// abi_lock. All pure BSD POSIX/VFS/FD/socket/signal/mm/sysctl syscalls run without it,
// matching XNU where BSD subsystems never contend on Mach IPC space locks.
static int64_t darwin_fileport_makeport(KernelTask *task, const uint64_t args[8]) {
    Instance *instance = task->process->instance;
    if (!instance || !instance->objects || !task->process->files) return -LINUX_EOPNOTSUPP;
    int fd = (int)args[0];
    uint64_t out_addr = args[1];
    if (!out_addr) return -LINUX_EFAULT;
    GuestFileDescription *desc = guest_fd_acquire(task->process->files->table, fd);
    if (!desc) return -LINUX_EBADF;
    const GuestFdResource *resource = guest_file_resource(desc);
    KernelObjectKey key = {.kind = KERNEL_OBJECT_DARWIN_FILEPORT};
    int err = 0;
    uint32_t ref = 0;
    unsigned flags = 0;
    int64_t native = instance->unix_host_handle ? instance->unix_host_handle(resource)
                   : resource->kind == GUEST_FILE_NATIVE ? (int64_t)resource->handle : -1;
    if (kernel_unix_file(resource, &ref, &flags) && instance->unix_sockets) {
        key.key[0] = (uint64_t)ref | ((uint64_t)flags << 32);
        key.key[1] = 1u; // UNIX socket endpoint
    } else if (native >= 0 && instance->hold_handle && instance->open_handle) {
        int64_t hold = 0;
        int open_flags = resource->ops && resource->ops->get_flags ? resource->ops->get_flags(resource->metadata) : KOPEN_RDWR;
        err = instance->hold_handle(instance, native, &hold);
        if (!err) {
            key.key[0] = (uint64_t)hold;
            key.key[1] = 2u | ((uint64_t)(open_flags < 0 ? KOPEN_RDWR : (unsigned)open_flags) << 32);
        }
    } else if (instance->hold_handle && instance->fetch_handle) {
        char vfs_path[DARWIN_PATH_MAX];
        if (kernel_files_describe_file(task->process->files, resource, vfs_path, sizeof(vfs_path)) == 0 && vfs_path[0] == '/') {
            int open_flags = resource->ops && resource->ops->get_flags ? resource->ops->get_flags(resource->metadata) : KOPEN_RDONLY;
            if (open_flags < 0) open_flags = KOPEN_RDONLY;
            size_t page_size = task->process->memory ? (size_t)task->process->memory->page_size : 16384u;
            int64_t mem_handle = -1;
            err = host_memory_create(page_size, &mem_handle);
            if (!err) {
                char *view = host_memory_map(mem_handle, page_size);
                err = view ? host_memory_grow(mem_handle, view, 0, page_size) : -LINUX_ENOMEM;
                if (!err) {
                    size_t plen = strlen(vfs_path);
                    if (plen >= page_size) err = -LINUX_ENAMETOOLONG;
                    else memcpy(view, vfs_path, plen + 1);
                }
                if (view) host_memory_unmap(view, page_size);
                int64_t hold = 0;
                if (!err) err = instance->hold_handle(instance, mem_handle, &hold);
                host_memory_close(mem_handle);
                if (!err) {
                    key.key[0] = (uint64_t)hold;
                    key.key[1] = 3u | ((uint64_t)(unsigned)open_flags << 32);
                }
            }
        } else {
            err = -LINUX_EOPNOTSUPP;
        }
    } else {
        err = -LINUX_EOPNOTSUPP;
    }
    guest_file_release(desc);
    if (err) return err;

    KernelObjectId id = {0};
    err = kernel_object_get(instance->objects, &key, &id);
    if (!err) err = kernel_object_darwin_memory_reference(instance->objects, id);
    if (!err) kernel_object_put(instance->objects, id);
    if (err) {
        if (kernel_object_valid(id)) kernel_object_put(instance->objects, id);
        if (((key.key[1] & 0xffffffffu) == 2u || (key.key[1] & 0xffffffffu) == 3u) && instance->release_handle)
            instance->release_handle(instance, (int64_t)key.key[0]);
        return err;
    }

    DarwinAbiState *state = &task->process->darwin;
    uint32_t name = darwin_receive_port(state, 0, 0, 0);
    if (!name) {
        kernel_object_receipt_drop(instance->objects, id);
        return -LINUX_ENOMEM;
    }
    DarwinPort *port = darwin_port(state, name);
    port->kind = DARWIN_PORT_FILEPORT;
    port->object = id;
    port->send_refs = 1;
    state->memory_instance = instance;
    if (guest_copy_out(task->process->memory, out_addr, &name, sizeof(name))) {
        darwin_object_port_drop(state, port);
        return -LINUX_EFAULT;
    }
    return 0;
}

static int64_t darwin_fileport_makefd(KernelTask *task, const uint64_t args[8]) {
    Instance *instance = task->process->instance;
    if (!instance || !instance->objects || !task->process->files) return -LINUX_EOPNOTSUPP;
    DarwinAbiState *state = &task->process->darwin;
    DarwinPort *port = darwin_port(state, (uint32_t)args[0]);
    if (!port || port->kind != DARWIN_PORT_FILEPORT || !port->send_refs) return -LINUX_EINVAL;
    KernelObjectKey key;
    if (kernel_object_key(instance->objects, port->object, &key) || key.kind != KERNEL_OBJECT_DARWIN_FILEPORT)
        return -LINUX_EINVAL;
    uint32_t subkind = (uint32_t)key.key[1];
    GuestFdResource adopted = {0};
    if (subkind == 1u && instance->unix_sockets) {
        uint32_t ref = (uint32_t)key.key[0];
        unsigned open_flags = (unsigned)(key.key[0] >> 32);
        int err = kernel_unix_hold(instance->unix_sockets, ref, instance->processes->self);
        if (err) return err;
        err = kernel_unix_file_adopt(instance->unix_sockets, ref, open_flags, &adopted);
        if (err) {
            kernel_unix_drop(instance->unix_sockets, ref, instance->processes->self);
            return err;
        }
        return guest_fd_add(task->process->files->table, adopted, 0);
    }
    if (subkind == 2u && instance->fetch_handle && instance->open_handle) {
        int64_t native = -1;
        unsigned open_flags = (unsigned)(key.key[1] >> 32);
        int err = instance->fetch_handle(instance, (int64_t)key.key[0], 0, &native);
        if (err) return err;
        err = instance->open_handle(instance, native, open_flags, &adopted);
        if (err) return err;
        return guest_fd_add(task->process->files->table, adopted, 0);
    }
    if (subkind == 3u && instance->fetch_handle) {
        int64_t mem_fd = -1;
        unsigned open_flags = (unsigned)(key.key[1] >> 32);
        int err = instance->fetch_handle(instance, (int64_t)key.key[0], 0, &mem_fd);
        if (err) return err;
        size_t page_size = task->process->memory ? (size_t)task->process->memory->page_size : 16384u;
        char vfs_path[DARWIN_PATH_MAX] = {0};
        char *view = host_memory_map(mem_fd, page_size);
        if (!view) {
            host_memory_close(mem_fd);
            return -LINUX_ENOMEM;
        }
        size_t max_copy = page_size < sizeof(vfs_path) ? page_size - 1 : sizeof(vfs_path) - 1;
        memcpy(vfs_path, view, max_copy);
        vfs_path[max_copy] = 0;
        host_memory_unmap(view, page_size);
        host_memory_close(mem_fd);
        KernelPath resolved;
        err = kernel_path_resolve(task->process->files, KERNEL_AT_FDCWD, vfs_path, KERNEL_PATH_FOLLOW, &resolved);
        if (err) return err;
        KernelOpened opened = {0};
        uint64_t reopen_flags = (uint64_t)open_flags & ~(uint64_t)(KOPEN_CREAT | KOPEN_EXCL | KOPEN_TRUNC);
        err = resolved.mount && resolved.mount->ops && resolved.mount->ops->open
                  ? resolved.mount->ops->open(resolved.mount->fs, resolved.node, resolved.rest, reopen_flags, 0, NULL, &opened)
                  : -LINUX_EOPNOTSUPP;
        kernel_path_release(&resolved);
        if (err) return err;
        return kernel_files_install(task->process->files->table, &opened, reopen_flags);
    }
    return -LINUX_EOPNOTSUPP;
}

static int darwin_syscall_needs_abi_lock(int64_t number) {
    if (number < 0) return 1; // Mach traps
    switch (number) {
    case 294: case 536: // shared_region_check_np, shared_region_map_and_slide_2_np
    case 297: case 298: case 299: case 300: case 301: case 302: case 303: case 304: case 305:
    case 306: case 307: case 308: case 309: // psynch mutex / cond / rwlock
    case 334: case 423: // __semwait_signal, __semwait_signal_nocancel
    case 358: case 428: case 429: case 430: case 431: case 432: // setaudit_addr, audit_session_*, fileport_*
    case 360: case 361: case 366: case 367: case 368: case 374: case 375: case 478: case 530: // bsdthread / workq / kevent_qos / kevent_id / kqueue_workloop_ctl
    case 381: // __mac_syscall
    case 499: // work_interval_ctl
    case 515: case 516: case 544: // ulock_wait, ulock_wake, ulock_wait2
        return 1;
    default:
        return 0;
    }
}

static int darwin_validate_guest_library(KernelTask *task, const DarwinHost *host, int fd, uint64_t address) {
    const GuestMemory *memory = task->process->memory;
    if (!task->process->darwin.executable_signer_verified)
        return host->validate_library ? host->validate_library(memory, fd, address) : -LINUX_ENOSYS;

    // fchecklv_t begins with the file offset of the Mach-O image selected by dyld.
    uint64_t offset;
    if (guest_copy_in(memory, address, &offset, sizeof(offset))) return -LINUX_EFAULT;
    GuestFileDescription *file = guest_fd_acquire(kernel_process_fds(task->process), fd);
    if (!file) return -LINUX_EBADF;
    int result = -LINUX_EACCES;
    // Validate the exact open backing. For now only physically read-only backings keep
    // the validated bytes stable between this call and the subsequent mapping.
    if (host->immutable_code && host->immutable_code(guest_file_resource(file))) {
        KernelFileBytes bytes;
        result = kernel_file_load(file, &bytes);
        if (!result) {
            DarwinCodesignResult verified;
            const uint8_t *signer = task->process->darwin.executable_signer;
            if (!darwin_codesign_verify_arm64_at(bytes.data, bytes.size, offset, &verified) ||
                memcmp(verified.signer, signer, sizeof(verified.signer)))
                result = -LINUX_EACCES;
            kernel_file_bytes_release(&bytes);
        }
    }
    guest_file_release(file);
    // Apple platform libraries (e.g. /usr/lib/libobjc-trampolines.dylib) and VMIA plugins
    // are signed by Apple/VMIA rather than the guest executable's third-party certificate;
    // delegate those to host F_CHECK_LV when same-signer verification does not match.
    if (result && host->validate_library)
        result = host->validate_library(memory, fd, address);
    return result;
}

GuestSyscallResult kernel_darwin_syscall(KernelTask *task,
                                        const DarwinHost *darwin,
                                        int64_t number, const uint64_t args[8], uint64_t *tls,
                                        uint64_t *second_result, DarwinThreadStart *continuation) {
    const GuestMemory *memory = task->process->memory;
    DarwinAbiState *state = &task->process->darwin;
    GuestSyscall call = {0};
    memcpy(call.args, args, sizeof(call.args));
    GuestSyscallResult result = {.value = -LINUX_ENOSYS};
    // Do not commit a thread-only identity to the whole process or lose it
    // across a program replacement. These transitions require reverting first.
    if (task->darwin.has_thread_ids) {
        switch (number) {
        case 23: case 80: case 126: case 127: case 181: case 182: case 183: case 243:
            result.value = -LINUX_EPERM;
            return result;
        case 2: case 59: case 244:
            result.value = -LINUX_ENOTSUP;
            return result;
        }
    }
    if (number >= 301 && number <= 305) { // psynch mutex and condition variable
        result.value = darwin_psynch_validate(task, darwin, number, args);
        if (result.value) return result;
    }
    int locked = darwin_syscall_needs_abi_lock(number);
    if (locked) {
        darwin_abi_lock_ensure(state);
        kernel_mutex_lock(&state->abi_lock);
        task->darwin.abi_lock_held = 1;
    }
    switch (number) {
    case -16: // mach_port_allocate
        result.value = args[0] != DARWIN_TASK_SELF ? DARWIN_MACH_SEND_INVALID_DEST :
                       args[1] != 1 && args[1] != 3 ? DARWIN_KERN_NOT_SUPPORTED :
                       darwin_receive_port_create(memory, state, args[2], 0, 5, 0,
                                                  args[1] == 3 ? DARWIN_PORT_SET : DARWIN_PORT_RECEIVE);
        break;
    case -20: result.value = darwin_port_move_member(state, args); break;
    case -21: result.value = darwin_port_insert_send(state, args); break;
    case -22: case -23:
        result.value = darwin_port_set_member(state, args, number == -22);
        break;
    case -28: result.value = DARWIN_TASK_SELF; break;
    case -24: result.value = darwin_port_construct(task, call.args); break;
    case -25:
        result.value = darwin_port_destruct(state, darwin, args);
        if (!result.value && args[1] == task->darwin.special_reply_port) task->darwin.special_reply_port = 0;
        break;
    case -26: result.value = darwin_receive_port(state, 0, 5, 0); break;
    case -27: {
        uint32_t name = task->darwin.self_port ? task->darwin.self_port : DARWIN_THREAD_SELF;
        DarwinPort *port = darwin_thread_right(state, name);
        if (port && port->send_refs < UINT16_MAX) ++port->send_refs;
        result.value = port ? name : DARWIN_MACH_PORT_NULL;
        break;
    }
    case -29:
        result.value = DARWIN_MACH_PORT_NULL;
        if (state->host_refs < UINT16_MAX) {
            ++state->host_refs;
            result.value = DARWIN_HOST_SELF;
        }
        break;
    case -18: {
        uint32_t name = (uint32_t)args[1];
        // XNU treats the null and dead sentinels as successful no-ops for a valid task.
        if (args[0] == DARWIN_TASK_SELF && (name == DARWIN_MACH_PORT_NULL || name == UINT32_MAX)) {
            result.value = DARWIN_KERN_SUCCESS;
            break;
        }
        const DarwinPort *port = darwin_port(state, name);
        unsigned right = 0;
        if (port && port->kind == DARWIN_PORT_DEAD) right = 4;
        else if (port && !port->send_refs && port->send_once_refs) right = 2;
        const uint64_t drop[] = {args[0], args[1], right, UINT32_MAX, 0, 0};
        result.value = darwin_iokit_port_mod_refs(task, darwin, drop);
        break;
    }
    case -19:
        result.value = darwin_iokit_port_mod_refs(task, darwin, call.args);
        if (!result.value && args[1] == task->darwin.special_reply_port && args[2] == 1)
            task->darwin.special_reply_port = 0;
        break;
    case -33: case -36: case -38:
        result.value = darwin_semaphore_trap(darwin, state, number, args);
        break;
    case -40:
        if (args[0] == DARWIN_TASK_SELF && (args[2] == 2 || args[2] == 5))
            kernel_darwin_poll_mach(task, darwin);
        result.value = darwin_port_get_attributes_trap(memory, state, args);
        break;
    case -41: case -42:
        result.value = darwin_port_guard(state, args, number == -41);
        break;
    case -43: result.value = darwin_activity_ids(task, darwin, args); break;
    case -44: case -45: { // task_name_for_pid, task_for_pid
        if (args[0] != DARWIN_TASK_SELF) { result.value = DARWIN_MACH_SEND_INVALID_DEST; break; }
        int32_t target_pid = (int32_t)args[1];
        if (target_pid == kernel_getpid(task)) {
            uint32_t self = DARWIN_TASK_SELF;
            result.value = guest_copy_out(memory, args[2], &self, sizeof(self)) ?
                DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
            break;
        }
        KernelProcessTable *table = kernel_cred_table(task->process);
        if (number == -45 || target_pid <= 0 || !table) {
            result.value = DARWIN_KERN_FAILURE;
            break;
        }
        KernelPidRecord rec;
        if (kernel_ptable_darwin_pidinfo(table, task->process->pid, target_pid, 0, NULL, &rec)) {
            result.value = DARWIN_KERN_FAILURE;
            break;
        }
        DarwinPort *tp = darwin_task_send_right(state, DARWIN_PORT_TASK_NAME, target_pid, rec.identity);
        if (!tp) { result.value = DARWIN_KERN_NO_SPACE; break; }
        if (guest_copy_out(memory, args[2], &tp->name, sizeof(tp->name))) {
            darwin_task_send_rollback(tp);
            result.value = DARWIN_KERN_INVALID_ADDRESS;
            break;
        }
        result.value = DARWIN_KERN_SUCCESS;
        break;
    }
    case -46: { // pid_for_task
        int32_t pid = -1;
        if (args[0] == DARWIN_TASK_SELF) {
            pid = kernel_getpid(task);
        } else {
            const DarwinPort *tp = darwin_port(state, (uint32_t)args[0]);
            if (tp && tp->kind == DARWIN_PORT_TASK_NAME && tp->send_refs) pid = tp->watch_pid;
        }
        if (pid < 0) { result.value = DARWIN_KERN_FAILURE; break; }
        result.value = guest_copy_out(memory, args[1], &pid, sizeof(pid)) ?
            DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
        break;
    }
    case -47:
        result.value = darwin_mach_rpc(task, darwin, args);
        if (result.value == DARWIN_KERN_NOT_SUPPORTED && (args[1] & MACH_SEND)) {
            uint32_t destination = (uint32_t)args[3];
            const DarwinPort *port = darwin_port(state, destination);
            DarwinSendFailure *failure = args[1] & MACH_RECEIVE ? &state->unsupported_rpc : &state->unsupported_send;
            *failure = (DarwinSendFailure){
                args[1], failure->count + 1, destination, (uint32_t)(args[4] >> 32),
                port ? (int)port->kind : -1,
            };
        }
        break;
    case -51: { // macx_triggers
        enum { SWAP_COMPACT_ENABLE = 0x20 };
        const KernelCredentials *cred = kernel_task_cred(task);
        result.value = DARWIN_KERN_NOT_SUPPORTED;
        // In an external-root instance the host already pages the VMIA address space.
        // The guest can enable that backing policy without changing host swap settings.
        if (args[2] == SWAP_COMPACT_ENABLE && kernel_ptable_darwin_external_root(kernel_cred_table(task->process)))
            result.value = cred->euid || !kernel_cred_capable(cred, KERNEL_CAP_SYS_ADMIN) ?
                DARWIN_KERN_PROTECTION_FAILURE : DARWIN_KERN_SUCCESS;
        break;
    }
    case -50:
        if (!kernel_darwin_receive_port(state, task->darwin.special_reply_port))
            task->darwin.special_reply_port = darwin_receive_port(state, 0, 1, 0);
        result.value = task->darwin.special_reply_port;
        break;
    case -59: // swtch_pri
    case -60: // swtch
    case -61: // thread_switch
        call.number = 124; // sched_yield
        break;
    case -70: result.value = darwin_task_voucher(memory, state, args); break;
    case -76: result.value = darwin_port_type(memory, state, args); break;
    case -77: result.value = darwin_port_request_notification(task, darwin, args); break;
    case -89: { // mach_timebase_info
        uint32_t timebase[2];
        if (!darwin->timebase || darwin->timebase(timebase)) {
            result.value = DARWIN_KERN_NOT_SUPPORTED;
        } else {
            result.value = guest_copy_out(memory, args[0], timebase, sizeof(timebase)) ?
                           DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
        }
        break;
    }
    case -91: case -92: case -93: case -94: case -95:
        result.value = darwin_timer_trap(task, darwin, number, args);
        break;
    case -100: { // iokit_user_client_trap
        const DarwinPort *port = darwin_port(state, (uint32_t)args[0]);
        if (port && port->send_refs && port->kind == DARWIN_PORT_SERVICE && darwin->iokit_trap) {
            result.value = darwin->iokit_trap(port->endpoint, (uint32_t)args[1],
                                              args[2], args[3], args[4], args[5], args[6], args[7]);
        } else if (port && port->send_refs && port->kind == DARWIN_PORT_IOKIT &&
                   port->iokit_object == IO_SURFACE_CLIENT) {
            uint32_t trap_sel = (uint32_t)args[1];
            if (trap_sel == 6)
                result.value = darwin_shared_event_wait(task, (uint32_t)args[2], args[3], args[4]);
            else if (trap_sel == 7)
                result.value = darwin_shared_event_signal(task, darwin, (uint32_t)args[2], args[3]);
            else
                result.value = kernel_darwin_surface_trap(task, port->name, args);
        } else {
            result.value = DARWIN_IO_RETURN_NOT_PERMITTED;
        }
        break;
    }
    case -10: case -12: case -14: case -15:
        result.value = darwin_mach_vm(task, number, call.args);
        break;
    case 1: call.number = 94; break;           // exit
    case 3: case 396: call.number = 63; break; // read, read_nocancel
    case 4: case 397:                         // write, write_nocancel
    case 121: case 412:                       // writev, writev_nocancel
    case 154: case 415:                       // pwrite, pwrite_nocancel
        if (guest_file_guard_flags(guest_fd_file((task->process->files ? task->process->files->table : NULL), (int)args[0])) & GUEST_FD_GUARD_WRITE)
            result.value = -LINUX_EPERM;
        else {
            GuestFileDescription *wdesc = task->process->files ? guest_fd_file(task->process->files->table, (int)args[0]) : NULL;
            uint8_t prev_nosigpipe = task->suppress_sigpipe;
            if (guest_file_nosigpipe(wdesc)) task->suppress_sigpipe = 1;
            call.number = number == 4 || number == 397 ? 64 : number == 121 || number == 412 ? 66 : 68;
            result = kernel_darwin_linux_syscall(task, &call);
            task->suppress_sigpipe = prev_nosigpipe;
            call.number = 0;
            if (result.value > 0 && !result.exited) {
                darwin_charge_write(task, darwin, (int)args[0], (uint64_t)result.value);
                if ((int)args[0] == 2 && (number == 4 || number == 397 || number == 121 || number == 412)) {
                    const char *oslog = getenv("ELFRUN_OSLOG_STDERR");
                    if (oslog && *oslog && darwin && darwin->trace_stderr) {
                        if (number == 4 || number == 397) {
                            char buf[1024];
                            size_t n = (size_t)result.value < sizeof(buf) ? (size_t)result.value : sizeof(buf);
                            if (!guest_copy_in(task->process->memory, args[1], buf, n))
                                darwin->trace_stderr(buf, n);
                        } else {
                            struct { uint64_t base, len; } iov[16];
                            int cnt = (int)args[2];
                            if (cnt > 16) cnt = 16;
                            if (cnt > 0 && !guest_copy_in(task->process->memory, args[1], iov, (size_t)cnt * sizeof(iov[0]))) {
                                for (int i = 0; i < cnt; ++i) {
                                    char buf[1024];
                                    size_t n = iov[i].len < sizeof(buf) ? (size_t)iov[i].len : sizeof(buf);
                                    if (n && !guest_copy_in(task->process->memory, iov[i].base, buf, n))
                                        darwin->trace_stderr(buf, n);
                                }
                            }
                        }
                    }
                }
            }
        }
        break;
    case 111: case 410: // sigsuspend takes a mask value
        result.value = kernel_sigsuspend_mask(task, kernel_darwin_signal_mask((uint32_t)args[0], 0));
        darwin_wait_mask_end(task, result.value);
        kernel_lock_release(task);
        break;
    case 5: case 398:                          // open, open_nocancel
        call.args[3] = call.args[2];
        call.args[2] = call.args[1];
        call.args[1] = call.args[0];
        call.args[0] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        result.value = darwin_open(task, &call, 0, 0);
        call.number = 0;
        break;
    case 441: // guarded_open_np
    case 484: { // guarded_open_dprotected_np
        // The caller chooses the guarded operations. A database can protect
        // descriptor ownership without requiring a guard for every write.
        if (!(args[2] & GUEST_FD_GUARD_DUP) || (args[2] & ~(uint64_t)GUEST_FD_GUARD_ALL) ||
            !(args[3] & DARWIN_O_CLOEXEC)) {
            result.value = -LINUX_EINVAL;
            break;
        }
        uint64_t guard;
        result.value = guest_copy_in(memory, args[1], &guard, sizeof(guard));
        if (result.value) break;
        if (!guard) { result.value = -LINUX_EINVAL; break; }
        call.args[0] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        call.args[1] = args[0];
        call.args[2] = args[3];
        call.args[3] = number == 484 ? args[6] : args[4];
        result.value = darwin_open(task, &call, guard, (unsigned)args[2]);
        break;
    }
    case 442: { // guarded_close_np
        uint64_t guard;
        result.value = guest_copy_in(memory, args[1], &guard, sizeof(guard));
        if (!result.value) darwin_kevent_detach(task, (int)args[0], &guard);
        if (!result.value) result.value = guest_fd_close_user((task->process->files ? task->process->files->table : NULL), (int)args[0], &guard);
        break;
    }
    case 443: // guarded_kqueue_np
        call = (GuestSyscall){.number = 20, .args = {0x80000 /* O_CLOEXEC */}};
        break;
    case 444: // change_fdguard_np
        result.value = guest_fd_file((task->process->files ? task->process->files->table : NULL), (int)args[0]) ? 0 : -LINUX_EBADF;
        break;
    case 485: case 486: case 487: { // guarded_write_np, guarded_pwrite_np, guarded_writev_np
        uint64_t guard;
        result.value = guest_copy_in(memory, args[1], &guard, sizeof(guard));
        if (result.value) break;
        const GuestFileDescription *file = guest_fd_file((task->process->files ? task->process->files->table : NULL), (int)args[0]);
        if (!file) { result.value = -LINUX_EBADF; break; }
        if ((guest_file_guard_flags(file) & GUEST_FD_GUARD_WRITE) && guest_file_guard(file) != guard) {
            result.value = -LINUX_EPERM;
            break;
        }
        call.args[0] = args[0];
        call.args[1] = args[2];
        call.args[2] = args[3];
        call.args[3] = args[4];
        call.number = number == 485 ? 64 : number == 486 ? 68 : 66;
        result = kernel_darwin_linux_syscall(task, &call);
        call.number = 0;
        if (result.value > 0 && !result.exited)
            darwin_charge_write(task, darwin, (int)args[0], (uint64_t)result.value);
        break;
    }
    case 458: result.value = darwin_coalition(task, args); break;
    case 459: result.value = darwin_coalition_info(task, args); break;
    case 532: result.value = darwin_coalition_ledger(task, args); break;
    case 446: { // proc_rlimit_control
        enum { DARWIN_RLIMIT_WAKEUPS_MONITOR = 1 };
        int32_t pid = (int32_t)args[0];
        // Darwin accepts this retired monitor request without changing the target.
        if ((pid == -1 || pid == kernel_getpid(task)) && (uint32_t)args[1] == DARWIN_RLIMIT_WAKEUPS_MONITOR)
            result.value = 0;
        break;
    }
    case 463: case 464:                        // openat, openat_nocancel
        if ((int)call.args[0] == DARWIN_AT_FDCWD) call.args[0] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        result.value = darwin_open(task, &call, 0, 0);
        call.number = 0;
        break;
    case 2: // fork
        memset(call.args, 0, sizeof(call.args));
        call.args[0] = 17; // SIGCHLD in the common process table
        call.number = 220;
        break;
    case 42: { // pipe returns its read and write descriptors in x0 and x1
        Instance *instance = task->process->instance;
        if (!instance || !instance->fifos || !instance->objects) break;
        int fds[2];
        const KernelCredentials *cred = kernel_task_cred(task);
        result.value = kernel_shared_pipe_create(instance, (task->process->files ? task->process->files->table : NULL), 0, cred->fsuid, cred->fsgid, fds);
        if (!result.value) {
            result.value = fds[0];
            *second_result = (uint64_t)fds[1];
        }
        break;
    }
    case 7: case 400: // wait4, wait4_nocancel
        if (args[2] & ~UINT64_C(0x13)) {
            result.value = -LINUX_EINVAL;
        } else {
            call.args[2] = (args[2] & 3) | ((args[2] & 0x10) >> 1);
            call.number = 260;
        }
        break;
    case 6: case 399: // close, close_nocancel
        darwin_kevent_detach(task, (int)args[0], NULL);
        call.number = 57;
        break;
    case 9: // link follows its source symbolic link
        call.args[3] = args[1];
        call.args[1] = args[0];
        call.args[0] = call.args[2] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        call.args[4] = KERNEL_AT_SYMLINK_FOLLOW;
        call.number = 37;
        break;
    case 471: { // linkat
        enum { DARWIN_AT_SYMLINK_FOLLOW = 0x40, DARWIN_AT_RESOLVE_BENEATH = 0x2000 };
        if ((uint32_t)args[4] & ~(uint32_t)(DARWIN_AT_SYMLINK_FOLLOW | DARWIN_AT_SYMLINK_NOFOLLOW_ANY | DARWIN_AT_RESOLVE_BENEATH)) {
            result.value = -LINUX_EINVAL;
            break;
        }
        if ((int)args[0] == DARWIN_AT_FDCWD) call.args[0] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        if ((int)args[2] == DARWIN_AT_FDCWD) call.args[2] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        call.args[4] = ((uint32_t)args[4] & DARWIN_AT_SYMLINK_FOLLOW) ? KERNEL_AT_SYMLINK_FOLLOW : 0;
        call.number = 37;
        break;
    }
    case 10: case 137:                       // unlink, rmdir
        call.args[1] = args[0];
        call.args[0] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        call.args[2] = number == 137 ? KERNEL_AT_REMOVEDIR : 0;
        call.number = 35;
        break;
    case 472: { // unlinkat
        enum { DARWIN_AT_RESOLVE_BENEATH = 0x2000, DARWIN_AT_NODELETEBUSY = 0x4000, DARWIN_AT_UNIQUE = 0x8000 };
        if (args[2] & ~(uint64_t)(DARWIN_AT_REMOVEDIR | DARWIN_AT_SYMLINK_NOFOLLOW_ANY |
                                  DARWIN_AT_RESOLVE_BENEATH | DARWIN_AT_NODELETEBUSY | DARWIN_AT_UNIQUE)) {
            result.value = -LINUX_EINVAL;
            break;
        }
        if ((int)args[0] == DARWIN_AT_FDCWD) call.args[0] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        call.args[2] = args[2] & DARWIN_AT_REMOVEDIR ? KERNEL_AT_REMOVEDIR : 0;
        unsigned path_flags = args[2] & DARWIN_AT_SYMLINK_NOFOLLOW_ANY ? KERNEL_PATH_NO_SYMLINKS : 0;
        result.value = kernel_files_unlinkat(task->process->files, memory, call.args, path_flags);
        break;
    }
    case 120: case 411: call.number = 65; break; // readv, readv_nocancel
    case 540: case 542: call.number = 69; break; // preadv, preadv_nocancel
    case 541: case 543:                          // pwritev, pwritev_nocancel
        if (guest_file_guard_flags(guest_fd_file((task->process->files ? task->process->files->table : NULL), (int)args[0])) & GUEST_FD_GUARD_WRITE)
            result.value = -LINUX_EPERM;
        else
            call.number = 70;
        break;
    case 12: call.number = 49; break;          // chdir
    case 13: call.number = 50; break;          // fchdir
    case 61:                                  // chroot
        result.value = kernel_cred_guest_id(task, KERNEL_UID_MAP, kernel_task_cred(task)->euid)
            ? -LINUX_EPERM : kernel_files_chroot(task->process->files, memory, args[0]);
        break;
    case 15: // chmod
        call.args[2] = args[1];
        call.args[1] = args[0];
        call.args[0] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        call.number = 53;
        break;
    case 467: // fchmodat
        if (args[3] & ~(uint64_t)(DARWIN_AT_SYMLINK_NOFOLLOW | DARWIN_AT_SYMLINK_NOFOLLOW_ANY | 0x2000u)) {
            result.value = -LINUX_EINVAL;
            break;
        }
        if ((int)args[0] == DARWIN_AT_FDCWD) call.args[0] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        call.args[3] = (args[3] & (DARWIN_AT_SYMLINK_NOFOLLOW | DARWIN_AT_SYMLINK_NOFOLLOW_ANY)) ? KERNEL_AT_SYMLINK_NOFOLLOW : 0;
        call.number = 452;
        break;
    case 123: call.number = 55; break;        // fchown
    case 124: call.number = 52; break;        // fchmod
    case 16: case 364: // chown, lchown
        call.args[3] = args[2];
        call.args[2] = args[1];
        call.args[1] = args[0];
        call.args[0] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        call.args[4] = number == 364 ? KERNEL_AT_SYMLINK_NOFOLLOW : 0;
        call.number = 54;
        break;
    case 468: // fchownat
        if (args[4] & ~(uint64_t)(DARWIN_AT_SYMLINK_NOFOLLOW | DARWIN_AT_SYMLINK_NOFOLLOW_ANY | 0x2000u)) {
            result.value = -LINUX_EINVAL;
            break;
        }
        if ((int)args[0] == DARWIN_AT_FDCWD) call.args[0] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        call.args[4] = (args[4] & (DARWIN_AT_SYMLINK_NOFOLLOW | DARWIN_AT_SYMLINK_NOFOLLOW_ANY)) ? KERNEL_AT_SYMLINK_NOFOLLOW : 0;
        call.number = 54;
        break;
    case 20: call.number = 172; break;         // getpid
    case 24: call.number = 174; break;         // getuid
    case 25: call.number = 175; break;         // geteuid
    case 33: { // access
        uint64_t mode = 0;
        int mode_err = darwin_translate_access_mode(task, args[1], 0, &mode);
        if (mode_err) {
            result.value = mode_err;
            break;
        }
        call.args[2] = mode;
        call.args[1] = args[0];
        call.args[0] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        call.number = 48;
        break;
    }
    case 34: result.value = darwin_chflags_at(task, KERNEL_AT_FDCWD, args[0], (uint32_t)args[1], 0); break;
    case 35: result.value = darwin_fchflags(task, (int)args[0], (uint32_t)args[1]); break;
    case 37: { // kill
        unsigned signal = (uint32_t)args[1];
        result.value = signal >= 32 ? -LINUX_EINVAL : -LINUX_EOPNOTSUPP;
        if (signal >= 32 || !kernel_cred_table(task->process)) break;
        uint64_t linux_mask = signal ? kernel_darwin_signal_mask(UINT64_C(1) << (signal - 1), 0) : 0;
        if (!signal || linux_mask)
            result.value = kernel_kill(task, (int32_t)args[0], linux_mask ? __builtin_ctzll(linux_mask) + 1 : 0);
        break;
    }
    case 128: // rename
        call.args[3] = args[1];
        call.args[1] = args[0];
        call.args[0] = call.args[2] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        call.number = 38;
        break;
    case 465: case 488: // renameat, renameatx_np
        if ((int)args[0] == DARWIN_AT_FDCWD) call.args[0] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        if ((int)args[2] == DARWIN_AT_FDCWD) call.args[2] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        if (number == 488) {
            enum { DARWIN_RENAME_SWAP = 2, DARWIN_RENAME_EXCL = 4 };
            uint32_t flags = (uint32_t)args[4];
            if (flags & ~(uint32_t)(DARWIN_RENAME_SWAP | DARWIN_RENAME_EXCL)) {
                result.value = -LINUX_EOPNOTSUPP;
                break;
            }
            call.args[4] = (flags & DARWIN_RENAME_SWAP ? KERNEL_RENAME_EXCHANGE : 0) |
                           (flags & DARWIN_RENAME_EXCL ? KERNEL_RENAME_NOREPLACE : 0);
            call.number = 276;
        } else call.number = 38;
        break;
    case 39: call.number = 173; break;         // getppid
    case 41: call.number = 23; break;          // dup
    case 43: call.number = 177; break;         // getegid
    case 46:
        kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
        result.value = darwin_sigaction(task, args);
        kernel_lock_release(task);
        break;
    case 48: case 329: result.value = darwin_sigprocmask(task, args); break;
    case 52: { // sigpending
        uint64_t pending = (kernel_signal_queue_pending(&task->pending) |
                            kernel_signal_queue_pending(&task->process->shared_pending)) & task->signal_mask;
        uint32_t dmask = (uint32_t)kernel_darwin_signal_mask(pending, 1);
        result.value = guest_copy_out(memory, args[0], &dmask, sizeof(dmask)) ? -LINUX_EFAULT : 0;
        break;
    }
    case 53: { // sigaltstack
        typedef struct { uint64_t ss_sp, ss_size; int32_t ss_flags, pad; } DarwinStackT;
        _Static_assert(sizeof(DarwinStackT) == 24, "Darwin stack_t ABI");
        DarwinStackT old = {
            .ss_sp = task->altstack.ss_sp,
            .ss_size = task->altstack.ss_size,
            .ss_flags = !task->altstack.ss_size ? 4 : task->altstack.ss_flags,
        };
        if (args[0]) {
            DarwinStackT upd;
            if (guest_copy_in(memory, args[0], &upd, sizeof(upd))) { result.value = -LINUX_EFAULT; break; }
            if (upd.ss_flags & ~4) { result.value = -LINUX_EINVAL; break; }
            if (upd.ss_flags & 4) {
                task->altstack = (LinuxStackT){0};
            } else {
                if (upd.ss_size < 32768) { result.value = -LINUX_ENOMEM; break; }
                task->altstack = (LinuxStackT){.ss_sp = upd.ss_sp, .ss_flags = 0, .ss_size = upd.ss_size};
            }
        }
        if (args[1] && guest_copy_out(memory, args[1], &old, sizeof(old))) result.value = -LINUX_EFAULT;
        else result.value = 0;
        break;
    }
    case 328: { // __pthread_kill
        int sig = (int)args[1];
        if (sig < 0 || sig > 31) { result.value = -LINUX_EINVAL; break; }
        int lsig = 0;
        if (sig) {
            uint64_t lmask = kernel_darwin_signal_mask(UINT64_C(1) << (unsigned)(sig - 1), 0);
            if (!lmask) { result.value = -LINUX_EINVAL; break; }
            lsig = __builtin_ctzll(lmask) + 1;
        }
        result.value = kernel_tkill(task, kernel_gettid(task), (uint64_t)lsig);
        break;
    }
    case 47: call.number = 176; break;         // getgid
    case 49: case 50: { // getlogin, setlogin
        char login[KERNEL_DARWIN_LOGIN_BYTES] = {0};
        int set = number == 50;
        if (set) {
            result.value = -LINUX_EPERM;
            const KernelCredentials *cred = kernel_task_cred(task);
            if (cred->euid || !kernel_cred_capable(cred, KERNEL_CAP_SYS_ADMIN)) break;
            result.value = guest_copy_string(memory, args[0], login, sizeof(login) - 1);
            if (result.value == -LINUX_ENAMETOOLONG) result.value = -LINUX_EINVAL;
            if (result.value) break;
        }
        result.value = kernel_ptable_darwin_login(kernel_cred_table(task->process), task->process->pid, login, set);
        if (!set && !result.value) {
            size_t length = args[1] > sizeof(login) ? sizeof(login) : (size_t)args[1];
            result.value = guest_copy_out(memory, args[0], login, length);
        }
        break;
    }
    case 54: result.value = darwin_ioctl(task, memory, args); break;
    case 57:                                 // symlink
        call.args[2] = args[1];
        call.args[1] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        call.number = 36;
        break;
    case 60: call.number = 166; break;         // umask
    case 82: call.number = 154; break;         // setpgid
    case 151: call.number = 155; break;        // getpgid
    case 117: call.number = 165; break;        // getrusage
    case 284: result.value = darwin_access_extended(task, memory, args); break;
    case 285: case 286: result.value = darwin_thread_ids(task, number == 285, args); break;
    case 310: call.number = 156; break;        // getsid
    case 187: call.number = 83; break;         // fdatasync
    case 240:                                  // listxattr
        if (args[3] & ~1u) result.value = -LINUX_EOPNOTSUPP;
        else call.number = (args[3] & 1u) ? 12 : 11;
        break;
    case 241:                                  // flistxattr
        if (args[3]) result.value = -LINUX_EOPNOTSUPP;
        else call.number = 13;
        break;
    case 466: { // faccessat
        int fd = (int)args[0] == DARWIN_AT_FDCWD ? KERNEL_AT_FDCWD : (int)args[0];
        uint64_t lflags = 0;
        if (args[3] & 0x10) lflags |= 0x200; // AT_EACCESS
        if (args[3] & 0x20) lflags |= 0x100; // AT_SYMLINK_NOFOLLOW
        uint64_t mode = 0;
        int mode_err = darwin_translate_access_mode(task, args[2], (args[3] & 0x10) != 0, &mode);
        if (mode_err) {
            result.value = mode_err;
            break;
        }
        call = (GuestSyscall){.number = 439, .args = {(uint64_t)(int64_t)fd, args[1], mode, lflags}};
        break;
    }
    case 473: { // readlinkat
        int fd = (int)args[0] == DARWIN_AT_FDCWD ? KERNEL_AT_FDCWD : (int)args[0];
        call = (GuestSyscall){.number = 78, .args = {(uint64_t)(int64_t)fd, args[1], args[2], args[3]}};
        break;
    }
    case 27: case 28: case 29: case 30: case 31: case 32:
    case 97: case 98: case 104: case 105: case 106: case 118: case 133: case 134: case 135:
    case 401: case 402: case 403: case 404: case 409: case 413:
        result.value = darwin_socket_call(task, number, args);
        break;
    case 474: // symlinkat
        if ((int)args[1] == DARWIN_AT_FDCWD) call.args[1] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        call.number = 36;
        break;
    case 58:                                 // readlink
        call.args[3] = call.args[2];
        call.args[2] = call.args[1];
        call.args[1] = call.args[0];
        call.args[0] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        call.number = 78;
        break;
    case 59: call.number = 221; break;         // execve
    case 73: call.number = 215; break;         // munmap
    case 74:                                   // mprotect (strip Darwin VM_PROT_COPY 0x10 on MAP_PRIVATE)
        call.args[2] &= ~(uint64_t)0x10;
        call.number = 226;
        break;
    case 36: result.value = 0; break;            // sync
    case 65: {                                   // msync
        uint64_t df = args[2];
        uint64_t lf = (df & 1u) | (df & 2u) | ((df & 0x10u) ? 4u : 0u);
        call.args[2] = lf;
        call.number = 227;
        break;
    }
    case 75: result.value = darwin_madvise(memory, args[0], args[1], (int)args[2]); break;
    case 78: result.value = darwin_mincore(memory, args[0], args[1], args[2]); break;
    case 95: case 408: call.number = 82; break; // fsync, fsync_nocancel
    case 131: call.number = 32; break;          // flock
    case 81:                                 // getpgrp
        call.args[0] = 0;
        call.number = 155;                   // getpgid(0)
        break;
    case 96: case 100: result.value = darwin_priority(task, args, number == 96); break;
    case 90:                                 // dup2
        if ((int)call.args[0] == (int)call.args[1]) {
            result.value = guest_fd_get_flags((task->process->files ? task->process->files->table : NULL), (int)call.args[0]);
            if (result.value >= 0) result.value = (int)call.args[0];
        } else {
            GuestFdTable *files = kernel_process_fds(task->process);
            const GuestFileDescription *source = guest_fd_file(files, (int)args[0]);
            if (source && !(guest_file_guard_flags(source) & GUEST_FD_GUARD_DUP) &&
                (!files->soft_limit || args[1] < (uint64_t)files->soft_limit))
                darwin_kevent_detach(task, (int)args[1], NULL);
            call.args[2] = 0;
            call.number = 24;                // dup3
        }
        break;
    case 92: case 406:                        // fcntl, fcntl_nocancel
        if (call.args[1] == DARWIN_F_GETPATH || call.args[1] == 102 /* F_GETPATH_NOFIRMLINK */) {
            result.value = darwin_getpath(task, memory, call.args);
        } else if ((call.args[1] == DARWIN_F_ADDFILESIGS_RETURN || call.args[1] == 83 /* F_ADDFILESIGS_FOR_DYLD_SIM */ ||
                    call.args[1] == 61 /* F_ADDFILESIGS */) &&
                   darwin->register_signature) {
            result.value = darwin->register_signature(memory, (int)call.args[0], call.args[2]);
        } else if (call.args[1] == DARWIN_F_CHECK_LV) {
            result.value = darwin_validate_guest_library(task, darwin, (int)call.args[0], call.args[2]);
        } else if (call.args[1] == 3) {        // F_GETFL
            result.value = darwin_file_status(task, &call);
            call.number = 0;
        } else if (call.args[1] == 4) {        // F_SETFL
            uint64_t df = call.args[2];
            uint64_t lf = ((df & 0x4) ? 0x800u : 0u) | ((df & 0x8) ? 0x400u : 0u);
            call.args[2] = lf;
            call.number = 25;
        } else if (call.args[1] == 67) {       // F_DUPFD_CLOEXEC
            call.args[1] = 1030;
            call.number = 25;
        } else if (call.args[1] == 51 || call.args[1] == 85) { // F_FULLFSYNC, F_BARRIERFSYNC
            call.number = 82;
        } else if (call.args[1] == 63) {       // F_GETPROTECTIONCLASS
            int64_t f = guest_fd_get_flags((task->process->files ? task->process->files->table : NULL), (int)call.args[0]);
            result.value = f < 0 ? f : 4;      // PROTECTION_CLASS_D
        } else if (call.args[1] == 73 || call.args[1] == 74) { // F_SETNOSIGPIPE, F_GETNOSIGPIPE
            GuestFdTable *table = task->process->files ? task->process->files->table : NULL;
            GuestFileDescription *fd_desc = table ? guest_fd_file(table, (int)call.args[0]) : NULL;
            if (!fd_desc) result.value = -LINUX_EBADF;
            else if (call.args[1] == 73) {
                guest_file_set_nosigpipe(fd_desc, call.args[2] != 0);
                result.value = 0;
            } else {
                result.value = guest_file_nosigpipe(fd_desc) ? 1 : 0;
            }
        } else if (call.args[1] == 42 || call.args[1] == 44 || call.args[1] == 45 || call.args[1] == 48 ||
                   call.args[1] == 64 || call.args[1] == 76 || call.args[1] == 101) {
            // F_PREALLOCATE, F_RDADVISE, F_RDAHEAD, F_NOCACHE, F_SETPROTECTIONCLASS, F_SINGLE_WRITER, F_SPECULATIVE_READ
            int64_t f = guest_fd_get_flags((task->process->files ? task->process->files->table : NULL), (int)call.args[0]);
            result.value = f < 0 ? f : 0;
        } else if (call.args[1] == 7 || call.args[1] == 8 || call.args[1] == 9 || call.args[1] == 10 ||
                   call.args[1] == 90 || call.args[1] == 91 || call.args[1] == 92 || call.args[1] == 93) {
            // F_GETLK(7), F_SETLK(8), F_SETLKW(9), F_SETLKWTIMEOUT(10),
            // F_OFD_SETLK(90), F_OFD_SETLKW(91), F_OFD_GETLK(92), F_OFD_SETLKWTIMEOUT(93)
            typedef struct {
                int64_t l_start, l_len;
                int32_t l_pid;
                int16_t l_type, l_whence;
            } DarwinFlock;
            _Static_assert(sizeof(DarwinFlock) == 24, "Darwin struct flock");
            DarwinFlock dfl;
            if (guest_copy_in(memory, call.args[2], &dfl, sizeof(dfl))) {
                result.value = -LINUX_EFAULT;
            } else {
                int16_t ltype = -1;
                if (dfl.l_type == 1) ltype = LINUX_F_RDLCK;      // Darwin F_RDLCK
                else if (dfl.l_type == 2) ltype = LINUX_F_UNLCK; // Darwin F_UNLCK
                else if (dfl.l_type == 3) ltype = LINUX_F_WRLCK; // Darwin F_WRLCK
                int lcmd = LINUX_F_GETLK;
                if (call.args[1] == 7) lcmd = LINUX_F_GETLK;
                else if (call.args[1] == 8) lcmd = LINUX_F_SETLK;
                else if (call.args[1] == 9 || call.args[1] == 10) lcmd = LINUX_F_SETLKW;
                else if (call.args[1] == 90) lcmd = LINUX_F_OFD_SETLK;
                else if (call.args[1] == 91 || call.args[1] == 93) lcmd = LINUX_F_OFD_SETLKW;
                else if (call.args[1] == 92) lcmd = LINUX_F_OFD_GETLK;
                LinuxFlock lfl = {
                    .type = ltype, .whence = dfl.l_whence,
                    .start = dfl.l_start, .len = dfl.l_len, .pid = dfl.l_pid,
                };
                int64_t rc = kernel_files_fcntl_lock(task->process->files, (int)call.args[0], lcmd, &lfl);
                if (!rc && (call.args[1] == 7 || call.args[1] == 92)) {
                    dfl.l_start = lfl.start;
                    dfl.l_len = lfl.len;
                    dfl.l_pid = lfl.pid;
                    dfl.l_whence = lfl.whence;
                    dfl.l_type = lfl.type == LINUX_F_RDLCK ? 1 : (lfl.type == LINUX_F_WRLCK ? 3 : 2);
                    if (guest_copy_out(memory, call.args[2], &dfl, sizeof(dfl))) rc = -LINUX_EFAULT;
                }
                result.value = rc;
            }
        } else if (call.args[1] <= 2) {        // F_DUPFD, F_GETFD, F_SETFD
            call.number = 25;
        }
        break;
    case 116: { // gettimeofday(tp, tzp, mach_absolute_time)
        uint64_t ticks = darwin && darwin->absolute_ticks ? darwin->absolute_ticks() : (uint64_t)kernel_clock_monotonic_ns();
        int64_t ns = kernel_clock_realtime_ns();
        struct { int64_t sec; int32_t usec; int32_t pad; } tv = {ns / 1000000000LL, (int32_t)((ns % 1000000000LL) / 1000LL), 0};
        if (args[0] && guest_copy_out(memory, args[0], &tv, sizeof(tv))) { result.value = -LINUX_EFAULT; break; }
        if (args[1]) {
            int32_t tz[2] = {0, 0};
            if (guest_copy_out(memory, args[1], tz, sizeof(tz))) { result.value = -LINUX_EFAULT; break; }
        }
        if (args[2] && guest_copy_out(memory, args[2], &ticks, sizeof(ticks))) { result.value = -LINUX_EFAULT; break; }
        result.value = 0;
        break;
    }
    case 126: call.number = 145; break; // setreuid
    case 127: call.number = 143; break; // setregid
    case 132: // mkfifo
        call.args[2] = UINT32_C(0010000) | ((uint32_t)args[1] & 07777);
        call.args[1] = args[0];
        call.args[0] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        call.args[3] = 0;
        call.number = 33;
        break;
    case 136: // mkdir
        call.args[2] = args[1];
        call.args[1] = args[0];
        call.args[0] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        call.number = 34;
        break;
    case 138: case 139: // utimes, futimes
        result.value = darwin_utimes(task, memory, args[0], args[1], number == 139);
        break;
    case 475: // mkdirat
        if ((int)args[0] == DARWIN_AT_FDCWD) call.args[0] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        call.number = 34;
        break;
    case 142: { // gethostuuid
        const KernelDarwinDevices *dev = task->process->instance ? task->process->instance->darwin_devices : NULL;
        const KernelDarwinIdentity *id = darwin_device_identity(dev);
        result.value = guest_copy_out(memory, args[0], id->platform, sizeof(id->platform)) ? -LINUX_EFAULT : 0;
        break;
    }
    case 147: // setsid has no arguments
        call.args[0] = call.args[1] = 0;
        call.number = 157;
        break;
    case 153: case 414: call.number = 67; break; // pread, pread_nocancel
    case 23: call.number = 146; break; // setuid
    case 79: call.number = 158; break; // getgroups
    case 80: case 243: call.number = 159; break; // setgroups, initgroups
    case 181: call.number = 144; break; // setgid
    case 182: case 183: // setegid, seteuid
        result.value = darwin_set_effective_id(task, number == 182 ? KERNEL_GID_MAP : KERNEL_UID_MAP, (uint32_t)args[0]);
        break;
    case 169: case 170: result.value = darwin_csops(task, args, number == 170); break;
    case 178: case 179: case 180: // kdebug_trace_string, kdebug_trace64, kdebug_trace
        result.value = 0;
        break;
    case 186: { // thread_selfcounts
        if (args[1] && args[2] >= 16) {
            uint64_t zeros[2] = {0, 0};
            result.value = guest_copy_out(memory, args[1], zeros, sizeof(zeros)) ? -LINUX_EFAULT : 0;
        } else {
            result.value = 0;
        }
        break;
    }
    case 191: case 192: { // pathconf, fpathconf
        int name = (int)args[1];
        switch (name) {
        case 1: result.value = 32767; break;  // _PC_LINK_MAX
        case 4: result.value = 255; break;    // _PC_NAME_MAX
        case 5: result.value = 1024; break;   // _PC_PATH_MAX
        case 6: result.value = 512; break;    // _PC_PIPE_BUF
        case 7: result.value = 1; break;      // _PC_CHOWN_RESTRICTED
        case 8: result.value = 1; break;      // _PC_NO_TRUNC
        case 11: result.value = 0; break;     // _PC_CASE_SENSITIVE
        case 12: result.value = 1; break;     // _PC_CASE_PRESERVING
        case 24: result.value = 1024; break;  // _PC_SYMLINK_MAX
        default: result.value = 0; break;
        }
        break;
    }
    case 203: case 204: case 324: case 325: // mlock, munlock, mlockall, munlockall
        result.value = 0;
        break;
    case 216: { // open_dprotected_np(path, flags, class, dpflags, mode)
        call.args[0] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        call.args[1] = args[0];
        call.args[2] = args[1];
        call.args[3] = args[4];
        result.value = darwin_open(task, &call, 0, 0);
        call.number = 0;
        break;
    }
    case 217: // fsgetpath_ext
        result.value = -LINUX_ENOENT;
        break;
    case 218: { // openat_dprotected_np(fd, path, flags, class, dpflags, mode)
        call.args[0] = (int)args[0] == DARWIN_AT_FDCWD ? (uint64_t)(int64_t)KERNEL_AT_FDCWD : args[0];
        call.args[1] = args[1];
        call.args[2] = args[2];
        call.args[3] = args[5];
        result.value = darwin_open(task, &call, 0, 0);
        call.number = 0;
        break;
    }
    case 323: // process_policy
    case 354: // setauid
        result.value = 0;
        break;
    case 332: { // __pthread_markcancel(int thread_port)
        uint32_t port_name = (uint32_t)args[0];
        if (!port_name || port_name == DARWIN_THREAD_SELF || port_name == task->darwin.self_port) {
            task->darwin.cancel_state |= 1u;
        } else {
            for (KernelTask *t = task->process->tasks; t; t = t->next_task) {
                if (t->darwin.self_port == port_name) {
                    t->darwin.cancel_state |= 1u;
                    break;
                }
            }
        }
        result.value = 0;
        break;
    }
    case 333: { // __pthread_canceled(int action)
        int action = (int)args[0];
        if (action == 0) { // check canceled
            result.value = ((task->darwin.cancel_state & 1u) && !(task->darwin.cancel_state & 2u))
                               ? 0 : -LINUX_EINVAL;
        } else if (action == 1) { // ENABLE
            task->darwin.cancel_state &= ~2u;
            result.value = 0;
        } else if (action == 2) { // DISABLE
            task->darwin.cancel_state |= 2u;
            result.value = 0;
        } else if (action == 3) { // DISABLE and check
            int was = (task->darwin.cancel_state & 1u) != 0;
            task->darwin.cancel_state |= 2u;
            result.value = was ? 0 : -LINUX_EINVAL;
        } else {
            result.value = -LINUX_EINVAL;
        }
        break;
    }
    case 194: case 195:                       // getrlimit, setrlimit
        result.value = darwin_resource_limit(task, &call, number == 195);
        call.number = 0;
        break;
    case 197: result.value = darwin_mmap(task, &call); break;
    case 199: call.number = 62; break;         // lseek
    case 200: call.number = 45; break;         // truncate
    case 201: call.number = 46; break;         // ftruncate
    case 202: case 274: result.value = darwin_sysctl(task, darwin, call.args, number == 274); break;
    case 220: result.value = darwin_getattrlist(task, darwin, memory, args); break;
    case 221:
        result.value = args[0] ? darwin_setattrlist(task, memory, KERNEL_AT_FDCWD, args[0], args + 1) : -LINUX_EFAULT;
        break;
    case 228: result.value = darwin_fgetattrlist(task, darwin, memory, args); break;
    case 229: result.value = darwin_setattrlist(task, memory, (int)args[0], 0, args + 1); break;
    case 234: case 235: // getxattr, fgetxattr
        result.value = darwin_xattr(task, memory, args, KFILE_GETXATTR, number == 235);
        break;
    case 236: case 237: // setxattr, fsetxattr
        result.value = darwin_xattr(task, memory, args, KFILE_SETXATTR, number == 237);
        break;
    case 238: case 239: // removexattr, fremovexattr
        result.value = darwin_xattr(task, memory, args, KFILE_REMOVEXATTR, number == 239);
        break;
    case 524: { // setattrlistat
        if (!args[1]) {
            result.value = -LINUX_EFAULT;
            break;
        }
        int fd = (int)args[0] == DARWIN_AT_FDCWD ? KERNEL_AT_FDCWD : (int)args[0];
        result.value = darwin_setattrlist(task, memory, fd, args[1], args + 2);
        break;
    }
    case 244: result.value = darwin_spawn(task, darwin, args); break;
    case 251: case 254: case 255: case 256: // System V semaphores
        result.value = darwin_sysv_ipc(task, KERNEL_DARWIN_SYSV_SEM);
        break;
    case 252: case 258: case 259: case 260: case 261: // System V message queues
        result.value = darwin_sysv_ipc(task, KERNEL_DARWIN_SYSV_MSG);
        break;
    case 253: case 262: case 263: case 264: case 265: // System V shared memory
        result.value = darwin_sysv_ipc(task, KERNEL_DARWIN_SYSV_SHM);
        break;
    case 266: case 267: result.value = darwin_shm(task, args, number == 267); break;
    case 242: case 245: // fsctl, ffsctl
        result.value = darwin_fsctl(task, darwin, args, number == 245);
        break;
    case 26: result.value = args[0] == 31 ? 0 : -LINUX_ENOSYS; break; // ptrace (PT_DENY_ATTACH)
    case 293: result.value = darwin_identitysvc(darwin, args); break; // identitysvc
    case 294: // shared_region_check_np
        // dyld has finished page-in linking. This backend does not offer that operation.
        if (call.args[0] == UINT64_MAX) result.value = 0;
        else if (!state->shared_cache_base) result.value = -LINUX_ENOMEM;
        else if (!call.args[0]) result.value = -LINUX_ENOTSUP;
        else result.value = guest_copy_out(memory, call.args[0], &state->shared_cache_base, sizeof(state->shared_cache_base));
        break;
    case 297: case 298: case 299: case 300: case 306: case 307: case 308: case 309:
        result.value = darwin_rwlock_op(task, darwin, number, args);
        break;
    case 301: case 302: result.value = darwin_mutex_wait_or_drop(task, darwin, args, number == 302); break;
    case 303: case 304: result.value = darwin_cond_signal(task, args, number == 303); break;
    case 305: result.value = darwin_cond_wait(task, darwin, args); break;
    case 312: result.value = 0; break; // psynch_cvclrprepost
    case 322: result.value = darwin_iopolicy(task, args); break;
    case 327: { // issetugid
        const KernelCredentials *cred = kernel_task_cred(task);
        result.value = task->secure_exec || cred->uid != cred->euid || cred->gid != cred->egid;
        break;
    }
    case 536: // shared_region_map_and_slide_2_np
        if (darwin->map_shared_cache)
            result.value = darwin_map_shared_cache(task, darwin, call.args);
        break;
    case 336: result.value = darwin_proc_info(task, call.args); break;
    case 338: case 339: case 340: case 469: case 470:
        result.value = darwin_stat(task, memory, call.args, number);
        break;
    case 344: result.value = darwin_getdirentries64(task, memory, args); break;
    case 461: result.value = darwin_getattrlistbulk(task, memory, args); break;
    case 345: result.value = darwin_statfs(task, memory, args[0], args[1]); break;
    case 346: result.value = darwin_fstatfs(task, memory, (int)args[0], args[1]); break;
    case 347: result.value = darwin_getfsstat(task, memory, args); break;
    case 351: result.value = darwin_auditon(task, darwin, args); break;
    case 353: {
        DarwinAuditInfo info = darwin_audit_info(task);
        result.value = guest_copy_out(memory, args[0], &info.uid, sizeof(info.uid));
        break;
    }
    case 357: {
        DarwinAuditInfo info = darwin_audit_query(task, darwin);
        size_t length = (uint32_t)args[1];
        if (length > sizeof(info)) length = sizeof(info);
        result.value = length ? guest_copy_out(memory, args[0], &info, length) : 0;
        break;
    }
    case 358: result.value = darwin_set_audit_info(task, args[0], args[1]); break;
    case 331: result.value = 0; break; // __disable_threadsignal
    case 334: case 423: result.value = darwin_semwait_signal(darwin, state, args); break;
    case 427: { // fsgetpath(buf, bufsize, fsid, objid)
        if (!darwin->fsgetpath) {
            result.value = -LINUX_ENOSYS;
        } else if (!args[0] || !args[1] || !args[2]) {
            result.value = -LINUX_EINVAL;
        } else {
            int32_t fsid[2] = {0, 0};
            if (guest_copy_in(memory, args[2], fsid, sizeof(fsid))) {
                result.value = -LINUX_EFAULT;
            } else {
                size_t cap = args[1] > 4096 ? 4096 : (size_t)args[1];
                char path_buf[4096];
                int64_t n = darwin->fsgetpath(fsid[0], fsid[1], args[3], path_buf, cap);
                if (n < 0) result.value = n;
                else if (guest_copy_out(memory, args[0], path_buf, (size_t)n)) result.value = -LINUX_EFAULT;
                else result.value = n;
            }
        }
        break;
    }
    case 428: // audit_session_self
        result.value = DARWIN_MACH_PORT_NULL;
        if (state->audit_refs < UINT16_MAX) {
            ++state->audit_refs;
            result.value = DARWIN_AUDIT_SESSION;
        }
        break;
    case 429: { // audit_session_join(mach_port_name_t port)
        uint32_t port_name = (uint32_t)args[0];
        if (port_name == DARWIN_AUDIT_SESSION && state->audit_refs) {
            result.value = darwin_audit_info(task).session;
        } else {
            DarwinPort *ap = darwin_port(state, port_name);
            if (!ap || ap->kind != DARWIN_PORT_AUDIT_SESSION || !ap->send_refs) {
                result.value = -LINUX_EINVAL;
            } else {
                DarwinAuditInfo info = darwin_audit_info(task);
                info.session = ap->watch_pid;
                darwin_audit_sync_initial_flag(&info);
                task->process->darwin_audit = info;
                result.value = info.session;
            }
        }
        break;
    }
    case 430: result.value = darwin_fileport_makeport(task, args); break;
    case 431: result.value = darwin_fileport_makefd(task, args); break;
    case 432: { // audit_session_port(au_asid_t asid, mach_port_name_t *portname)
        int32_t asid = (int32_t)args[0];
        if (asid < 100000 || !args[1]) { result.value = -LINUX_EINVAL; break; }
        uint32_t name = darwin_receive_port(state, 0, 0, 0);
        if (!name) { result.value = -LINUX_ENOMEM; break; }
        DarwinPort *ap = darwin_port(state, name);
        ap->kind = DARWIN_PORT_AUDIT_SESSION;
        ap->watch_pid = asid;
        ap->send_refs = 1;
        if (guest_copy_out(memory, args[1], &name, sizeof(name))) {
            *ap = (DarwinPort){0};
            result.value = -LINUX_EFAULT;
        } else {
            result.value = 0;
        }
        break;
    }
    case 361: { // bsdthread_terminate
        DarwinAbiThread *thread = &task->darwin;
        result.value = -LINUX_EINVAL;
        if (args[2] && args[2] != thread->self_port && args[2] != DARWIN_THREAD_SELF) break;
        // dispatch_main may exit the initial pthread while its workqueue keeps the process alive.
        // Its stack is part of the program's address space and can still hold pthread metadata.
        if (thread->self_port && args[0] && args[1]) {
            GuestSyscall unmap = {.number = 215, .args = {args[0], args[1]}};
            kernel_darwin_linux_syscall(task, &unmap);
        }
        uint64_t signal[8] = {args[3]};
        if (args[3]) darwin_semaphore_trap(darwin, state, -33, signal);
        DarwinPort *reply = kernel_darwin_receive_port(state, thread->special_reply_port);
        if (reply) {
            darwin_mach_clear(state, darwin, reply);
            *reply = (DarwinPort){0};
        }
        kernel_darwin_workqueue_thread_exit(task, darwin);
        kernel_darwin_discard_thread_port(state, thread->self_port);
        result = (GuestSyscallResult){.exited = GUEST_EXIT_THREAD};
        break;
    }
    case 372: result.value = kernel_gettid(task); break;
    case 381: result.value = darwin_mac_syscall(task, darwin, args); break;
    case 93: case 407: result.value = darwin_select(task, args, 0); break; // select, select_nocancel
    case 394: case 395: result.value = darwin_select(task, args, 1); break; // pselect, pselect_nocancel
    case 230: case 417: result.value = darwin_poll(task, args); break; // poll, poll_nocancel
    case 362: call = (GuestSyscall){.number = 20, .args = {0}}; break; // kqueue -> epoll_create1(0)
    case 363: case 369: result.value = darwin_kevent(task, darwin, args, number == 369); break; // kevent, kevent64
    case 360: case 366: case 367: case 368: case 374: case 375: case 478: case 530:
        result.value = kernel_darwin_workqueue(task, darwin, number, args, continuation);
        break;
    case 373: { // ledger
        uint32_t cmd = (uint32_t)args[0];
        if (cmd == 0 && args[2]) { // LEDGER_INFO
            uint8_t zero[56] = {0};
            result.value = guest_copy_out(memory, args[2], zero, sizeof(zero)) ? -LINUX_EFAULT : 0;
        } else if ((cmd == 1 || cmd == 2) && args[3]) { // LEDGER_ENTRY_INFO, LEDGER_TEMPLATE_INFO
            int64_t zero = 0;
            result.value = guest_copy_out(memory, args[3], &zero, sizeof(zero)) ? -LINUX_EFAULT : 0;
        } else {
            result.value = 0;
        }
        break;
    }
    case 440: { // memorystatus_control
        uint32_t cmd = (uint32_t)args[0];
        if ((cmd == 8 || cmd == 11 || cmd == 15) && args[3] && args[4] && args[4] <= 256) {
            uint8_t zero[256] = {0};
            result.value = guest_copy_out(memory, args[3], zero, (size_t)args[4]) ? -LINUX_EFAULT : 0;
        } else {
            result.value = 0;
        }
        break;
    }
    case 454: // system_override
        result.value = 0;
        break;
    case 462: case 517: // clonefileat, fclonefileat -> ENOTSUP triggers standard copyfile fallback
        result.value = -LINUX_EOPNOTSUPP;
        break;
    case 482: { // thread_selfusage -> non-zero monotonic mach timebase ticks (0 causes clock_gettime(CLOCK_THREAD_CPUTIME_ID) to fail)
        uint64_t ticks = darwin && darwin->absolute_ticks
            ? darwin->absolute_ticks()
            : (uint64_t)kernel_clock_monotonic_ns();
        if (ticks == 0) ticks = 1;
        result.value = (int64_t)(ticks & INT64_MAX);
        break;
    }
    case 494: { // persona
        uint32_t op = (uint32_t)args[0];
        if (op == 3 && args[3]) { // PERSONA_OP_GET
            uint32_t id = 0;
            result.value = guest_copy_out(memory, args[3], &id, sizeof(id)) ? -LINUX_EFAULT : 0;
        } else if ((op == 4 || op == 6) && args[2]) { // PERSONA_OP_INFO, PERSONA_OP_PIDINFO
            uint32_t ver = 0;
            if (guest_copy_in(memory, args[2], &ver, sizeof(ver))) result.value = -LINUX_EFAULT;
            else {
                uint8_t info[336] = {0};
                memcpy(info, &ver, sizeof(ver));
                result.value = guest_copy_out(memory, args[2], info, sizeof(info)) ? -LINUX_EFAULT : 0;
            }
        } else {
            result.value = 0;
        }
        break;
    }
    case 520: // terminate_with_payload
        call.args[0] = args[0];
        call.args[1] = 9; // SIGKILL
        call.number = 129; // kill
        break;
    case 521: // abort_with_payload
        call.args[0] = (uint64_t)kernel_getpid(task);
        call.args[1] = 6; // SIGABRT
        call.number = 129; // kill
        break;
    case 529: // os_fault_with_payload
        result.value = 0;
        break;
    case 483: { // csrctl (CSR_SYSCALL_CHECK=0, CSR_SYSCALL_GET_ACTIVE_CONFIG=1, CSR_SYSCALL_CHECK_ALLOW_DEVICE_CONFIGURATION=2)
        uint32_t op = (uint32_t)args[0];
        if (op == 0 || op == 2) {
            result.value = 0;
        } else if (op == 1) {
            uint32_t cfg = 0x7fu;
            if (args[2] < sizeof(cfg)) result.value = -LINUX_EINVAL;
            else result.value = guest_copy_out(memory, args[1], &cfg, sizeof(cfg)) ? -LINUX_EFAULT : 0;
        } else {
            result.value = -LINUX_EINVAL;
        }
        break;
    }
    case 499: { // work_interval_ctl
        uint32_t op = (uint32_t)args[0];
        uint64_t arg = args[2], len = args[3];
        result.value = 0;
        if (op == 1) { // CREATE
            uint64_t id = ++state->last_activity_id;
            if (len < sizeof(id) || guest_copy_out(memory, arg, &id, sizeof(id))) result.value = -LINUX_EFAULT;
        } else if (op == 4) { // CREATE2
            struct { uint64_t id; uint32_t port, flags; } params = {0};
            if (len < sizeof(params) || guest_copy_in(memory, arg, &params, sizeof(params))) {
                result.value = -LINUX_EFAULT;
            } else {
                params.id = ++state->last_activity_id;
                if (params.flags & 1u) { // WORK_INTERVAL_FLAG_JOINABLE
                    uint32_t name = darwin_receive_port(state, 0, 0, 0);
                    if (name) {
                        DarwinPort *port = darwin_port(state, name);
                        port->send_refs = 1;
                        params.port = name;
                    }
                }
                if (guest_copy_out(memory, arg, &params, sizeof(params))) result.value = -LINUX_EFAULT;
            }
        }
        break;
    }
    case 500: result.value = darwin_entropy(task, darwin, call.args[0], call.args[1]); break; // getentropy
    case 515: case 516: case 544: result.value = darwin_ulock(task, darwin, number, args); break;
    case 0x80000000:                           // ARM64 thread_set_tsd_base
        if (args[3] == 2) {
            *tls = args[0];
            result.value = 0;
        }
        break;
    default: break;
    }
    if (call.number) {
        result = kernel_darwin_linux_syscall(task, &call);
        // XNU credentials (p_ucred) are process-wide; Linux setuid/setgid/setreuid/setregid/setgroups
        // only update the calling task, so propagate them to all sibling threads on Darwin.
        if (result.value == 0 &&
            (number == 23 || number == 80 || number == 126 || number == 127 || number == 181 || number == 243)) {
            KernelCredentials cred = *kernel_task_cred(task);
            for (KernelTask *thread = task->process->tasks; thread; thread = thread->next_task) {
                if (thread != task) kernel_cred_commit(thread, &cred);
                thread->secure_exec = task->secure_exec;
            }
        }
    }
    {
        uint32_t pos = task->darwin.trace_ring_pos++;
        int64_t enter_ns = task->darwin.trace_enter_ns;
        int64_t now_ns = enter_ns ? kernel_clock_monotonic_ns() : 0;
        task->darwin.trace_ring[pos & (DARWIN_TRACE_RING - 1)] = (DarwinTraceEntry){
            .number = number,
            .ret = result.value,
            .enter_ns = enter_ns,
            .dur_ns = enter_ns && now_ns >= enter_ns ? now_ns - enter_ns : 0,
            .arg0 = args[0],
            .arg1 = args[1],
            .pc = task->darwin.trace_pc,
        };
    }
    if (locked) {
        task->darwin.abi_lock_held = 0;
        darwin_abi_unlock_raw(task->process, state);
    }
    return result;
}

static void darwin_inherit_registered(DarwinAbiState *state, uint32_t handles[3], int allow_owned) {
    if (!state->channels) return;
    for (size_t i = 0; i < 3; ++i) {
        const DarwinPort *port = darwin_port(state, state->registered_ports[i]);
        if (port && (allow_owned || port->channel_owner != state->channels->table->self)) handles[i] = port->channel;
    }
}

static void darwin_restore_registered(DarwinAbiState *state, KernelChannels *channels, const uint32_t handles[3],
                                      DarwinPort *reused_page0) {
    // After a multithreaded host fork, never call free() or calloc() on the parent's copied
    // heap allocations (not async-signal-safe and can abort/deadlock on host malloc locks).
    // When reused_page0 is provided, zero and reuse page 0 so up to 3 inherited ports import
    // without touching host malloc.
    kernel_darwin_surface_forget(state, 0);
    // An unoptimized aggregate assignment puts a second, >1 MiB ABI
    // state on the fork child's stack. Reset the existing storage in place.
    memset(state, 0, sizeof(*state));
    state->channels = channels;
    if (reused_page0) {
        memset(reused_page0, 0, DARWIN_PORT_PAGE * sizeof(*reused_page0));
        state->port_pages[0] = reused_page0;
    }
    for (size_t i = 0; i < 3; ++i)
        if (handles[i]) state->registered_ports[i] = darwin_mach_import(state, handles[i], 0);
}

void kernel_darwin_fork(DarwinAbiState *state) {
    state->pending_vault = (DarwinVaultLabel){0};
    uint32_t handles[3] = {0};
    darwin_inherit_registered(state, handles, 1);
    DarwinBootstrapPort bootstrap = state->bootstrap;
    uint32_t access = state->task_access_channel;
    uint32_t debug = state->debug_control_channel;
    if (debug) kernel_channel_sender_add(state->channels, debug);
    int storage_folders = state->storage_folders;
    enum DarwinPlatformCode platform_code = state->platform_code;
    uint64_t shared_cache_base = state->shared_cache_base;
    int signer_verified = state->executable_signer_verified;
    uint8_t signer[sizeof(state->executable_signer)];
    memcpy(signer, state->executable_signer, sizeof(signer));
    DarwinPort *reused_page0 = state->port_pages[0];
    // Drop copied heap pointers without calling free() (unsafe after multithreaded host fork).
    state->sandbox_references = NULL;
    state->sandbox_reference_count = 0;
    state->active_channel_ports = NULL;
    state->active_channel_count = state->active_channel_cap = 0;
    state->poll_mach_buf = NULL;
    darwin_restore_registered(state, state->channels, handles, reused_page0);
    state->bootstrap = bootstrap;
    state->task_access_channel = access;
    state->debug_control_channel = debug;
    state->storage_folders = storage_folders;
    state->platform_code = platform_code;
    state->shared_cache_base = shared_cache_base;
    state->executable_signer_verified = signer_verified;
    memcpy(state->executable_signer, signer, sizeof(signer));
    kernel_mutex_init_fair(&state->abi_lock);
    state->abi_lock_ready = 1;
}

void kernel_darwin_set_platform_code(KernelProcess *process, enum DarwinPlatformCode code) {
    enum DarwinPlatformCode old = process->darwin.platform_code;
    if (old == code) return;
    process->darwin.platform_code = code;
    if (old == DARWIN_PLATFORM_CODE_VERIFIED || code == DARWIN_PLATFORM_CODE_VERIFIED)
        kernel_ptable_set_darwin_platform(kernel_cred_table(process), process->pid,
                                          code == DARWIN_PLATFORM_CODE_VERIFIED);
}

static void darwin_release_resources(DarwinAbiState *state, const DarwinHost *darwin) {
    state->pending_vault = (DarwinVaultLabel){0};
    darwin_sandbox_references_clear(state);
    if (state->debug_control_channel) {
        kernel_channel_sender_drop(state->channels, state->debug_control_channel);
        state->debug_control_channel = 0;
    }
    for (size_t i = 0; i < state->port_slots; ++i) {
        DarwinPort *port = darwin_port_at(state, i);
        if (port->counted_sender && port->channel && state->channels) {
            kernel_channel_sender_drop(state->channels, port->channel);
            port->counted_sender = 0;
        }
        if (port->kind == DARWIN_PORT_REMOTE && port->send_once_refs) {
            for (uint32_t r = 0; r < port->send_once_refs; ++r)
                darwin_mach_send_once_notify(state, port);
            port->send_once_refs = 0;
        }
        if (port->channel_owner || port->messages || port->receiver || port->receivers || port->members || port->sets)
            darwin_mach_clear(state, darwin, port);
        if (port->kind == DARWIN_PORT_SERVICE && port->endpoint && darwin->service_release)
            darwin->service_release(port->endpoint);
        if (darwin_object_port(port)) darwin_object_port_drop(state, port);
    }
    if (state->gpu_ready) {
        kernel_gpu_context_destroy(&state->gpu);
        state->gpu_ready = 0;
    }
    if (state->channel_notify_armed || state->channel_writable_armed) {
        Instance *inst = state->memory_instance;
        if (!inst && kernel_current && kernel_current->process && &kernel_current->process->darwin == state)
            inst = kernel_current->process->instance;
        if (inst && inst->wake && inst->events) {
            kernel_wake_disarm(inst->wake, &inst->events->channel_notify);
            kernel_wake_disarm(inst->wake, &inst->events->channel_writable);
        }
        state->channel_notify_armed = state->channel_writable_armed = 0;
    }
    kernel_darwin_surface_forget(state, 1);
    kernel_instance_reap_darwin_backings(state->memory_instance);
}

// A dedicated worker is about to _exit. Finish cross-process notifications and release
// shared resources, but keep the namespace locked until the host reclaims the process.
// A sibling in kevent64 may still be walking port_pages, and Mach waiters can retain
// pointers into those pages across a sleep. Never destroy their mutex or reopen it.
void kernel_darwin_worker_exit(KernelProcess *process, const DarwinHost *darwin) {
    DarwinAbiState *state = &process->darwin;
    darwin_abi_lock_ensure(state);
    if (!kernel_current || kernel_current->process != process || !kernel_current->darwin.abi_lock_held) {
        if (!kernel_mutex_trylock(&state->abi_lock)) {
            // A fatal signal can arrive with SIGNAL held. An ABI owner may need it to finish.
            kernel_block_begin_current();
            kernel_mutex_lock(&state->abi_lock);
            kernel_block_end_current();
        }
    }
    darwin_release_resources(state, darwin);
}

void kernel_darwin_reset(DarwinAbiState *state, const DarwinHost *darwin, int preserve_registered) {
    uint32_t handles[3] = {0};
    DarwinBootstrapPort bootstrap = preserve_registered ? state->bootstrap : (DarwinBootstrapPort){0};
    uint32_t access = preserve_registered ? state->task_access_channel : 0;
    uint32_t debug = preserve_registered ? state->debug_control_channel : 0;
    if (debug) state->debug_control_channel = 0; // transfer the reference across exec
    if (preserve_registered) darwin_inherit_registered(state, handles, 0);
    darwin_release_resources(state, darwin);
    free(state->active_channel_ports);
    state->active_channel_ports = NULL;
    state->active_channel_count = state->active_channel_cap = 0;
    free(state->poll_mach_buf);
    state->poll_mach_buf = NULL;
    for (size_t p = 0; p < DARWIN_PORT_PAGES; ++p) {
        free(state->port_pages[p]);
        state->port_pages[p] = NULL;
    }
    if (state->abi_lock_ready) {
        kernel_mutex_destroy(&state->abi_lock);
        state->abi_lock_ready = 0;
    }
    darwin_restore_registered(state, state->channels, handles, NULL);
    state->bootstrap = bootstrap;
    state->task_access_channel = access;
    state->debug_control_channel = debug;
    kernel_mutex_init_fair(&state->abi_lock);
    state->abi_lock_ready = 1;
}

// Versions 1-3 used the client tags before the two VP registry entries
// were inserted. Decode their swapped LIFS/APFS tags before shifting clients.
static uint16_t darwin_snapshot_iokit_tag(uint16_t object) {
    _Static_assert(IO_LIFS == 31 && IO_APFS_CONTAINER == 32 && IO_APPLE_KEYSTORE == 33,
                   "stable IOKit snapshot tags");
    if (object == IO_LIFS) return IO_SURFACE_CLIENT;
    if (object == IO_APFS_CONTAINER) return IO_FRAMEBUFFER_CLIENT;
    if (object == IO_SURFACE_CLIENT - 2) return IO_LIFS;
    if (object == IO_FRAMEBUFFER_CLIENT - 2) return IO_APFS_CONTAINER;
    return object >= 33 ? object + 2 : object;
}

void kernel_darwin_snapshot_save(SnapshotWriter *out, const KernelProcess *process) {
    if (!out || !process) return;
    const DarwinAbiState *st = &process->darwin;
    // Version 2 stores only the process identity. Never restore a restricted
    // worker with the process's potentially more privileged credentials.
    for (const KernelTask *t = process->tasks; t; t = t->next_task) {
        if (t->darwin.has_thread_ids) {
            if (!out->error) out->error = -LINUX_ENOTSUP;
            return;
        }
    }
    // Version 4 widened the IOKit masks. Only add a third pending
    // pool (version 5) when a cooperative request needs to survive.
    unsigned version = 4;
    for (unsigned q = 1; q <= 6; ++q)
        if (st->workqueue.pending[DARWIN_WORKQ_COOPERATIVE][q]) version = 5;
    snapshot_begin(out, SNAPSHOT_DARWIN_PROCESS, SNAPSHOT_REQUIRED | SNAPSHOT_VERSION(version));
    snapshot_put_u64(out, st->shared_cache_base);
    snapshot_put_u32(out, (uint32_t)st->platform_code);
    snapshot_put_u32(out, st->next_port);
    snapshot_put_u32(out, st->host_refs);
    snapshot_put_u32(out, st->bootstrap_refs);
    snapshot_put_u32(out, st->bootstrap.channel);
    snapshot_put_u32(out, (uint32_t)st->bootstrap.cleared);
    snapshot_put_u32(out, st->task_access_channel);
    snapshot_put_u32(out, st->debug_control_channel);
    snapshot_put_u32(out, st->clock_refs[0]);
    snapshot_put_u32(out, st->clock_refs[1]);
    snapshot_put_u32(out, st->registered_ports[0]);
    snapshot_put_u32(out, st->registered_ports[1]);
    snapshot_put_u32(out, st->registered_ports[2]);
    snapshot_put_u32(out, st->restartable_count);
    snapshot_put_u32(out, st->restartable_sync);
    snapshot_put_u32(out, st->audit_graphics);
    snapshot_put_u32(out, st->audit_refs);
    snapshot_put_u32(out, st->last_activity_id);
    snapshot_put_u32(out, (uint32_t)st->storage_folders);
    snapshot_put_bytes(out, st->executable_uuid, sizeof(st->executable_uuid));
    for (int hi = 0; hi < 3; ++hi) {
        snapshot_put_u32(out, st->hid_queues[hi].wake_port);
        snapshot_put_u32(out, st->hid_queues[hi].queue_size);
        snapshot_put_u64(out, st->hid_queues[hi].queue_addr);
        snapshot_put_u64(out, st->hid_queues[hi].last_raw);
        snapshot_put_u32(out, (uint32_t)st->hid_queues[hi].has_last);
    }
    if (st->restartable_count <= 64) {
        for (uint32_t i = 0; i < st->restartable_count; ++i) {
            snapshot_put_u64(out, st->restartable[i].location);
            snapshot_put_u16(out, st->restartable[i].length);
            snapshot_put_u16(out, st->restartable[i].recovery_offset);
            snapshot_put_u32(out, st->restartable[i].flags);
        }
    }
    // Active Darwin ports + queued in-process Mach packets.
    uint32_t active_ports = 0;
    for (uint32_t i = 0; i < st->port_slots; ++i) {
        const DarwinPort *p = darwin_port_at((DarwinAbiState *)st, i);
        if (p && p->name) ++active_ports;
    }
    snapshot_put_u32(out, st->port_slots);
    snapshot_put_u32(out, active_ports);
    for (uint32_t i = 0; i < st->port_slots; ++i) {
        const DarwinPort *p = darwin_port_at((DarwinAbiState *)st, i);
        if (!p || !p->name) continue;
        snapshot_put_u32(out, i);
        snapshot_put_u64(out, p->guard);
        snapshot_put_u64(out, p->watch_identity);
        snapshot_put_u32(out, (uint32_t)p->watch_pid);
        snapshot_put_u32(out, p->name);
        snapshot_put_u32(out, p->options);
        snapshot_put_u32(out, p->queue_limit);
        snapshot_put_u32(out, p->send_refs);
        snapshot_put_u32(out, p->send_once_refs);
        snapshot_put_u32(out, p->kind);
        snapshot_put_u32(out, p->slot);
        snapshot_put_u32(out, p->dead_refs);
        snapshot_put_u32(out, p->endpoint);
        snapshot_put_u32(out, p->sequence);
        snapshot_put_u32(out, p->channel);
        snapshot_put_u32(out, (uint32_t)p->channel_owner);
        snapshot_put_u32(out, p->sets);
        snapshot_put_u32(out, p->timer);
        snapshot_put_u64(out, p->timer_expiration);
        snapshot_put_u64(out, (uint64_t)p->timer_deadline);
        snapshot_put_u32(out, p->service_flags);
        snapshot_put_u16(out, p->iokit_object);
        snapshot_put_u64(out, p->iokit_matches);
        snapshot_put_u64(out, p->iokit_remaining);
        snapshot_put_u32(out, p->object.index);
        snapshot_put_u32(out, p->object.generation);
        snapshot_put_u32(out, (uint32_t)p->count);
        snapshot_put_u32(out, p->make_send_count);
        snapshot_put_u32(out, p->dead_name_notify);
        snapshot_put_u32(out, p->no_senders_notify);
        snapshot_put_u32(out, p->no_senders_sync);
        snapshot_put_u32(out, p->send_possible_notify);
        snapshot_put_u8(out, p->send_possible_armed);
        snapshot_put_u8(out, p->counted_sender);
        snapshot_put_u8(out, p->members ? 1 : 0);
        if (p->members) snapshot_put_bytes(out, p->members, DARWIN_PORT_WORDS * sizeof(uint64_t));
        uint32_t pkt_count = 0;
        for (const DarwinMachPacket *pkt = p->messages; pkt; pkt = pkt->next) ++pkt_count;
        snapshot_put_u32(out, pkt_count);
        for (const DarwinMachPacket *pkt = p->messages; pkt; pkt = pkt->next) {
            uint32_t body_len = pkt->header.size >= sizeof(DarwinMachHeader)
                                    ? pkt->header.size - (uint32_t)sizeof(DarwinMachHeader)
                                    : 0;
            snapshot_put_u32(out, (uint32_t)pkt->from_channel);
            snapshot_put_bytes(out, &pkt->header, sizeof(pkt->header));
            snapshot_put_bytes(out, pkt->audit, sizeof(pkt->audit));
            snapshot_put_u32(out, pkt->backup_name);
            snapshot_put_u64(out, pkt->backup_guard);
            snapshot_put_u32(out, body_len);
            if (body_len) snapshot_put_bytes(out, pkt->body, body_len);
        }
    }
    // Workqueue state (events & workloops; hashes & bitsets rebuilt on restore).
    const DarwinWorkqueue *wq = &st->workqueue;
    snapshot_put_u64(out, wq->pthread_entry);
    snapshot_put_u64(out, wq->workqueue_entry);
    snapshot_put_bytes(out, &wq->registration, sizeof(wq->registration));
    snapshot_put_bytes(out, &wq->config, sizeof(wq->config));
    snapshot_put_u32(out, wq->pthread_size);
    snapshot_put_u32(out, wq->opened);
    snapshot_put_u32(out, wq->workers);
    snapshot_put_u32(out, wq->memory_pressure_started);
    snapshot_put_bytes(out, wq->pending, version >= 5 ? sizeof(wq->pending) : 2 * sizeof(wq->pending[0]));
    uint32_t wl_count = 0;
    for (size_t i = 0; i < DARWIN_WORKQ_WORKLOOPS_MAX; ++i)
        if (wq->workloops[i].id) ++wl_count;
    snapshot_put_u32(out, wl_count);
    for (size_t i = 0; i < DARWIN_WORKQ_WORKLOOPS_MAX; ++i) {
        if (!wq->workloops[i].id) continue;
        snapshot_put_u64(out, wq->workloops[i].id);
        snapshot_put_u32(out, wq->workloops[i].event_count);
    }
    uint32_t ev_count = 0;
    for (size_t i = 0; i < wq->event_high_water && i < DARWIN_WORKQ_EVENTS_MAX; ++i)
        if (wq->events[i].event.filter) ++ev_count;
    snapshot_put_u32(out, ev_count);
    for (size_t i = 0; i < wq->event_high_water && i < DARWIN_WORKQ_EVENTS_MAX; ++i) {
        if (!wq->events[i].event.filter) continue;
        snapshot_put_u32(out, (uint32_t)i);
        snapshot_put_bytes(out, &wq->events[i], sizeof(wq->events[i]));
    }
    // Per-thread Darwin state.
    uint32_t tcount = 0;
    for (const KernelTask *t = process->tasks; t; t = t->next_task) ++tcount;
    snapshot_put_u32(out, tcount);
    for (const KernelTask *t = process->tasks; t; t = t->next_task) {
        snapshot_put_u32(out, (uint32_t)t->tid);
        snapshot_put_u64(out, t->darwin.stack_bottom);
        snapshot_put_u64(out, t->darwin.pthread);
        snapshot_put_u64(out, t->darwin.workloop);
        snapshot_put_u32(out, t->darwin.self_port);
        snapshot_put_u32(out, t->darwin.special_reply_port);
        snapshot_put_u32(out, t->darwin.priority);
        snapshot_put_u32(out, t->darwin.voucher);
        snapshot_put_u32(out, t->darwin.restart_pending);
        snapshot_put_u32(out, t->darwin.event_manager);
    }
    snapshot_end(out);
}

int kernel_darwin_snapshot_restore(SnapshotReader *in, unsigned version, KernelProcess *process,
                                   KernelTask *const *tasks, size_t task_count) {
    if (!in || !process) return 0;
    DarwinAbiState *st = &process->darwin;
    kernel_darwin_abi_init(process);
    if (!st->channels && process->instance) st->channels = process->instance->channels;
    st->shared_cache_base = snapshot_get_u64(in);
    st->platform_code = (enum DarwinPlatformCode)snapshot_get_u32(in);
    st->next_port = snapshot_get_u32(in);
    st->host_refs = snapshot_get_u32(in);
    st->bootstrap_refs = snapshot_get_u32(in);
    st->bootstrap.channel = snapshot_get_u32(in);
    st->bootstrap.cleared = (int)snapshot_get_u32(in);
    st->task_access_channel = snapshot_get_u32(in);
    if (version >= 3) st->debug_control_channel = snapshot_get_u32(in);
    st->clock_refs[0] = snapshot_get_u32(in);
    st->clock_refs[1] = snapshot_get_u32(in);
    st->registered_ports[0] = snapshot_get_u32(in);
    st->registered_ports[1] = snapshot_get_u32(in);
    st->registered_ports[2] = snapshot_get_u32(in);
    st->restartable_count = snapshot_get_u32(in);
    st->restartable_sync = snapshot_get_u32(in);
    st->audit_graphics = snapshot_get_u32(in);
    st->audit_refs = snapshot_get_u32(in);
    st->last_activity_id = snapshot_get_u32(in);
    st->storage_folders = (int)snapshot_get_u32(in);
    snapshot_get_bytes(in, st->executable_uuid, sizeof(st->executable_uuid));
    for (int hi = 0; hi < 3; ++hi) {
        st->hid_queues[hi].wake_port = snapshot_get_u32(in);
        st->hid_queues[hi].queue_size = snapshot_get_u32(in);
        st->hid_queues[hi].queue_addr = snapshot_get_u64(in);
        st->hid_queues[hi].last_raw = snapshot_get_u64(in);
        st->hid_queues[hi].has_last = (int)snapshot_get_u32(in);
    }
    if (st->restartable_count > 64) return -LINUX_EINVAL;
    for (uint32_t i = 0; i < st->restartable_count; ++i) {
        st->restartable[i].location = snapshot_get_u64(in);
        st->restartable[i].length = snapshot_get_u16(in);
        st->restartable[i].recovery_offset = snapshot_get_u16(in);
        st->restartable[i].flags = snapshot_get_u32(in);
    }
    uint32_t port_slots = snapshot_get_u32(in);
    uint32_t active_ports = snapshot_get_u32(in);
    if (port_slots > DARWIN_PORTS || active_ports > port_slots) return -LINUX_EINVAL;
    for (uint32_t pg = 0; pg * DARWIN_PORT_PAGE < port_slots; ++pg) {
        if (!st->port_pages[pg]) {
            st->port_pages[pg] = calloc(DARWIN_PORT_PAGE, sizeof(DarwinPort));
            if (!st->port_pages[pg]) return -LINUX_ENOMEM;
        }
    }
    st->port_slots = port_slots;
    for (uint32_t n = 0; n < active_ports; ++n) {
        uint32_t idx = snapshot_get_u32(in);
        if (idx >= port_slots || in->error) return -LINUX_EINVAL;
        DarwinPort *p = darwin_port_at(st, idx);
        memset(p, 0, sizeof(*p));
        p->guard = snapshot_get_u64(in);
        p->watch_identity = snapshot_get_u64(in);
        p->watch_pid = (int32_t)snapshot_get_u32(in);
        p->name = snapshot_get_u32(in);
        p->options = snapshot_get_u32(in);
        p->queue_limit = snapshot_get_u32(in);
        p->send_refs = snapshot_get_u32(in);
        p->send_once_refs = snapshot_get_u32(in);
        p->kind = snapshot_get_u32(in);
        p->slot = snapshot_get_u32(in);
        p->dead_refs = snapshot_get_u32(in);
        p->endpoint = snapshot_get_u32(in);
        p->sequence = snapshot_get_u32(in);
        p->channel = snapshot_get_u32(in);
        p->channel_owner = (int32_t)snapshot_get_u32(in);
        p->sets = snapshot_get_u32(in);
        p->timer = snapshot_get_u32(in);
        p->timer_expiration = snapshot_get_u64(in);
        p->timer_deadline = (int64_t)snapshot_get_u64(in);
        p->service_flags = snapshot_get_u32(in);
        uint16_t saved_iokit_object = snapshot_get_u16(in);
        p->iokit_object = version >= 4 ? saved_iokit_object : darwin_snapshot_iokit_tag(saved_iokit_object);
        if (version >= 2) {
            p->iokit_matches = version >= 4 ? snapshot_get_u64(in) : snapshot_get_u32(in);
            p->iokit_remaining = version >= 4 ? snapshot_get_u64(in) : snapshot_get_u32(in);
            uint32_t obj_idx = snapshot_get_u32(in);
            uint32_t obj_gen = snapshot_get_u32(in);
            if (obj_idx && process->instance && process->instance->objects && process->instance->snapshot_coord &&
                (p->kind == DARWIN_PORT_MEMORY_ENTRY || p->kind == DARWIN_PORT_SURFACE)) {
                const KernelSnapshotDarwinBacking *b =
                    snapshot_coord_find_darwin_backing(process->instance->snapshot_coord, obj_idx, obj_gen);
                if (b && kernel_object_darwin_backing_attach(process->instance->objects, b->new_id) == 0)
                    p->object = b->new_id;
            }
        } else {
            p->iokit_matches = snapshot_get_u16(in);
            p->iokit_remaining = snapshot_get_u16(in);
        }
        p->count = (int32_t)snapshot_get_u32(in);
        p->make_send_count = snapshot_get_u32(in);
        p->dead_name_notify = snapshot_get_u32(in);
        p->no_senders_notify = snapshot_get_u32(in);
        p->no_senders_sync = snapshot_get_u32(in);
        p->send_possible_notify = snapshot_get_u32(in);
        p->send_possible_armed = snapshot_get_u8(in);
        p->counted_sender = snapshot_get_u8(in);
        uint8_t has_members = snapshot_get_u8(in);
        if (has_members) {
            p->members = calloc(DARWIN_PORT_WORDS, sizeof(uint64_t));
            if (!p->members) return -LINUX_ENOMEM;
            snapshot_get_bytes(in, p->members, DARWIN_PORT_WORDS * sizeof(uint64_t));
        }
        uint32_t pkt_count = snapshot_get_u32(in);
        for (uint32_t k = 0; k < pkt_count; ++k) {
            int from_ch = (int)snapshot_get_u32(in);
            DarwinMachHeader hdr;
            uint32_t audit[8];
            snapshot_get_bytes(in, &hdr, sizeof(hdr));
            snapshot_get_bytes(in, audit, sizeof(audit));
            uint32_t bname = snapshot_get_u32(in);
            uint64_t bguard = snapshot_get_u64(in);
            uint32_t body_len = snapshot_get_u32(in);
            if (body_len > MACH_MESSAGE_MAX || in->error) return -LINUX_EINVAL;
            DarwinMachPacket *pkt = calloc(1, sizeof(*pkt) + ((body_len + 3u) & ~3u));
            if (!pkt) return -LINUX_ENOMEM;
            pkt->from_channel = from_ch;
            pkt->header = hdr;
            memcpy(pkt->audit, audit, sizeof(audit));
            pkt->backup_name = bname;
            pkt->backup_guard = bguard;
            if (body_len) snapshot_get_bytes(in, pkt->body, body_len);
            if (p->last_message) p->last_message->next = pkt;
            else p->messages = pkt;
            p->last_message = pkt;
            ++p->message_count;
        }
    }
    DarwinWorkqueue *wq = &st->workqueue;
    memset(wq, 0, sizeof(*wq));
    wq->pthread_entry = snapshot_get_u64(in);
    wq->workqueue_entry = snapshot_get_u64(in);
    snapshot_get_bytes(in, &wq->registration, sizeof(wq->registration));
    snapshot_get_bytes(in, &wq->config, sizeof(wq->config));
    wq->pthread_size = snapshot_get_u32(in);
    wq->opened = snapshot_get_u32(in);
    wq->workers = snapshot_get_u32(in);
    wq->memory_pressure_started = snapshot_get_u32(in);
    snapshot_get_bytes(in, wq->pending, version >= 5 ? sizeof(wq->pending) : 2 * sizeof(wq->pending[0]));
    uint32_t wl_count = snapshot_get_u32(in);
    if (wl_count > DARWIN_WORKQ_WORKLOOPS_MAX) return -LINUX_EINVAL;
    for (uint32_t i = 0; i < wl_count; ++i) {
        wq->workloops[i].id = snapshot_get_u64(in);
        wq->workloops[i].event_count = snapshot_get_u32(in);
    }
    uint32_t ev_count = snapshot_get_u32(in);
    if (ev_count > DARWIN_WORKQ_EVENTS_MAX) return -LINUX_EINVAL;
    for (uint32_t i = 0; i < ev_count; ++i) {
        uint32_t idx = snapshot_get_u32(in);
        if (idx >= DARWIN_WORKQ_EVENTS_MAX || in->error) return -LINUX_EINVAL;
        snapshot_get_bytes(in, &wq->events[idx], sizeof(wq->events[idx]));
        if (wq->events[idx].event.filter == -8) { // EVFILT_MACHPORT: resync pending with restored queue
            const DarwinPort *port = kernel_darwin_receive_port(st, (uint32_t)wq->events[idx].event.ident);
            wq->events[idx].pending = (port && port->message_count) ? 1u : 0u;
        }
    }
    kernel_darwin_workqueue_rebuild_index(wq);
    uint32_t tcount = snapshot_get_u32(in);
    for (uint32_t i = 0; i < tcount; ++i) {
        int32_t tid = (int32_t)snapshot_get_u32(in);
        uint64_t sb = snapshot_get_u64(in);
        uint64_t pt = snapshot_get_u64(in);
        uint64_t wl = snapshot_get_u64(in);
        uint32_t sp = snapshot_get_u32(in);
        uint32_t srp = snapshot_get_u32(in);
        uint32_t prio = snapshot_get_u32(in);
        uint32_t vch = snapshot_get_u32(in);
        uint32_t rp = snapshot_get_u32(in);
        uint32_t em = snapshot_get_u32(in);
        KernelTask *matched = NULL;
        for (size_t j = 0; j < task_count; ++j) {
            if (tasks[j] && tasks[j]->tid == tid) {
                matched = tasks[j];
                break;
            }
        }
        if (!matched) {
            for (KernelTask *t = process->tasks; t; t = t->next_task) {
                if (t->tid == tid) {
                    matched = t;
                    break;
                }
            }
        }
        if (matched) {
            matched->darwin.stack_bottom = sb;
            matched->darwin.pthread = pt;
            matched->darwin.workloop = wl;
            matched->darwin.self_port = sp;
            matched->darwin.special_reply_port = srp;
            matched->darwin.priority = prio;
            matched->darwin.voucher = vch;
            matched->darwin.restart_pending = rp;
            matched->darwin.event_manager = em;
        }
    }
    st->mach_poll_dirty = 1;
    return in->error;
}

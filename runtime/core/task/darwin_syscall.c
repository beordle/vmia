#include "core/task/darwin_syscall.h"
#include "core/task/darwin_workqueue.h"
#include "core/errno_map.h"
#include "core/event/waiter.h"
#include "core/fd/sys_file.h"
#include "core/fs/overlayfs.h"
#include "core/instance/process_table.h"
#include "core/mm/mm.h"
#include "core/task/clock.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_process.h"
#include "core/task/task.h"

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
    case LINUX_ENAMETOOLONG: return 63;
    default: return error > 0 && error <= LINUX_ERANGE ? error : 5;
    }
}

static int darwin_open_flags(uint64_t guest, uint64_t *common) {
    static const struct { uint64_t darwin, common; } flag[] = {
        {DARWIN_O_NONBLOCK, KOPEN_NONBLOCK}, {DARWIN_O_APPEND, KOPEN_APPEND},
        {DARWIN_O_NOCTTY, KOPEN_NOCTTY}, {DARWIN_O_CREAT, KOPEN_CREAT}, {DARWIN_O_TRUNC, KOPEN_TRUNC},
        {DARWIN_O_EXCL, KOPEN_EXCL}, {DARWIN_O_NOFOLLOW, KOPEN_NOFOLLOW},
        {DARWIN_O_DIRECTORY, KOPEN_DIRECTORY}, {DARWIN_O_CLOEXEC, KOPEN_CLOEXEC},
    };
    *common = guest & DARWIN_O_ACCMODE;
    guest &= ~(uint64_t)DARWIN_O_ACCMODE;
    for (size_t i = 0; i < sizeof(flag) / sizeof(flag[0]); ++i) {
        if (guest & flag[i].darwin) *common |= flag[i].common;
        guest &= ~flag[i].darwin;
    }
    return guest ? -LINUX_EINVAL : 0;
}

static int64_t darwin_open(KernelTask *task, const GuestHost *host, GuestSyscall *call) {
    unsigned flags = 0;
    if (call->args[2] & DARWIN_O_NOFOLLOW_ANY) {
        flags = KERNEL_PATH_NO_SYMLINKS;
        call->args[2] &= ~(uint64_t)DARWIN_O_NOFOLLOW_ANY;
        if (call->args[2] & DARWIN_O_NOFOLLOW) return -LINUX_EINVAL;
    }
    int error = darwin_open_flags(call->args[2], &call->args[2]);
    if (error) return error;
    if (flags) return kernel_files_openat(host->kernel_files, task->process->memory, call->args, flags);
    call->number = 56;
    return linux_aarch64_syscall(task, host, call).value;
}

static int darwin_getpath(const GuestHost *host, const GuestMemory *memory, const uint64_t args[6]) {
    KernelFiles *files = host->kernel_files;
    const GuestFdResource *file = guest_fd_get(files->table, (int)args[0]);
    if (!file) return -LINUX_EBADF;
    char path[DARWIN_PATH_MAX];
    int error = kernel_files_describe_file(files, file, path, sizeof(path));
    return error ? error : guest_copy_out(memory, args[2], path, strlen(path) + 1);
}

static int darwin_stat(const GuestHost *host, const GuestMemory *memory, const uint64_t args[6], int64_t syscall) {
    KernelFiles *files = host->kernel_files;
    KernelStat st;
    int error;
    uint64_t output = args[1];
    if (syscall == 339) { // fstat64
        GuestFileDescription *file = guest_fd_acquire(files->table, (int)args[0]);
        if (!file) return -LINUX_EBADF;
        error = kernel_file_stat(file, &st);
        guest_file_release(file);
    } else if (syscall == 470) { // fstatat, fstatat64
        int dirfd = (int)args[0] == DARWIN_AT_FDCWD ? KERNEL_AT_FDCWD : (int)args[0];
        if (args[3] & ~(uint64_t)DARWIN_AT_SYMLINK_NOFOLLOW) return -LINUX_EINVAL;
        unsigned flags = args[3] & DARWIN_AT_SYMLINK_NOFOLLOW ? KERNEL_AT_SYMLINK_NOFOLLOW : 0;
        error = kernel_files_stat_at(files, memory, dirfd, args[1], flags, &st);
        output = args[2];
    } else {
        unsigned flags = syscall == 340 ? KERNEL_AT_SYMLINK_NOFOLLOW : 0;
        error = kernel_files_stat_at(files, memory, KERNEL_AT_FDCWD, args[0], flags, &st);
    }
    if (error) return error;
    DarwinStat64 result = {
        .dev = (int32_t)st.dev, .ino = st.ino, .mode = (uint16_t)st.mode,
        .nlink = (uint16_t)st.nlink, .uid = st.uid, .gid = st.gid, .rdev = (int32_t)st.rdev,
        .size = st.size, .blksize = (int32_t)st.blksize, .blocks = st.blocks,
        .atime = {st.atime.sec, st.atime.nsec}, .mtime = {st.mtime.sec, st.mtime.nsec},
        .ctime = {st.ctime.sec, st.ctime.nsec}, .birthtime = {st.btime.sec, st.btime.nsec},
    };
    return guest_copy_out(memory, output, &result, sizeof(result));
}

static int darwin_statfs(const GuestHost *host, const GuestMemory *memory, uint64_t name, uint64_t output) {
    enum { MNT_RDONLY = 1, MNT_ROOTFS = 0x4000 };
    char pathname[DARWIN_PATH_MAX];
    int error = guest_copy_string(memory, name, pathname, sizeof(pathname));
    if (error) return error;
    if (!*pathname) return -LINUX_ENOENT;
    KernelPath path;
    error = kernel_path_resolve(host->kernel_files, KERNEL_AT_FDCWD, pathname, KERNEL_PATH_FOLLOW, &path);
    if (error) return error;
    const KernelMount *mount = path.mount;
    KernelStatfs status = {0};
    error = mount->ops->statfs ? mount->ops->statfs(mount->fs, path.node, path.rest, &status) : -LINUX_EOPNOTSUPP;
    DarwinStatfs64 result = {
        .block_size = (uint32_t)status.f_bsize, .io_size = (int32_t)status.f_frsize,
        .blocks = status.f_blocks, .blocks_free = status.f_bfree, .blocks_available = status.f_bavail,
        .files = status.f_files, .files_free = status.f_ffree, .fsid = {status.f_fsid[0], status.f_fsid[1]},
    };
    if (mount->flags & KERNEL_MOUNT_READ_ONLY) result.flags |= MNT_RDONLY;
    if (!strcmp(mount->prefix, "/")) result.flags |= MNT_ROOTFS;
    strcpy(result.type_name, mount->ops == &kernel_overlayfs_ops ? "overlay" : "vmia");
    strcpy(result.mounted_on, mount->prefix);
    kernel_path_release(&path);
    return error ? error : guest_copy_out(memory, output, &result, sizeof(result));
}

static int64_t darwin_mmap(KernelTask *task, const GuestHost *host, GuestSyscall *call) {
    const GuestMemory *memory = task->process->memory;
    const uint64_t flags = call->args[3];
    if (flags & ~(uint64_t)(DARWIN_MAP_SHARED | DARWIN_MAP_PRIVATE | DARWIN_MAP_FIXED | DARWIN_MAP_ANON | DARWIN_MAP_UNIX03)) return -LINUX_EINVAL;
    const uint64_t mask = memory->page_size - 1;
    const uint64_t length = call->args[1];
    if (!length || length > SIZE_MAX - mask) return -LINUX_EINVAL;
    const size_t mapped = (size_t)((length + mask) & ~mask);
    if ((flags & DARWIN_MAP_FIXED) &&
        ((call->args[0] & mask) ||
         guest_memory_prefix(memory, (GuestAddress){call->args[0]}, mapped, 0) != mapped))
        return -LINUX_EINVAL;
    call->args[3] = (flags & (DARWIN_MAP_SHARED | DARWIN_MAP_PRIVATE | DARWIN_MAP_FIXED)) |
                    ((flags & DARWIN_MAP_ANON) ? LINUX_MAP_ANONYMOUS : 0);
    call->number = 222;
    int64_t result = linux_aarch64_syscall(task, host, call).value;
    call->number = 0;
    return result;
}

static int64_t darwin_entropy(const DarwinHost *darwin, const GuestMemory *memory, uint64_t address, uint64_t count) {
    unsigned char bytes[256];
    if (count > sizeof(bytes)) return -LINUX_EIO;
    if (!darwin->entropy) return -LINUX_ENOSYS;
    darwin->entropy(bytes, (size_t)count);
    return guest_copy_out(memory, address, bytes, (size_t)count);
}

static uint32_t darwin_receive_port(DarwinAbiState *state, uint32_t options, uint32_t limit, uint64_t guard) {
    for (size_t i = 0; i < sizeof(state->ports) / sizeof(state->ports[0]); ++i) {
        DarwinPort *slot = &state->ports[i];
        if (slot->name) continue;
        if (state->next_port == UINT32_MAX - DARWIN_BOOTSTRAP) return DARWIN_MACH_PORT_NULL;
        uint32_t name = DARWIN_BOOTSTRAP + ++state->next_port;
        *slot = (DarwinPort){.guard = guard, .name = name, .options = options, .queue_limit = limit,
                             .send_refs = (options & 0x10u) != 0};
        return name;
    }
    return DARWIN_MACH_PORT_NULL;
}

static int darwin_port_construct(const GuestMemory *memory, DarwinAbiState *state, const uint64_t args[6]) {
    enum { CONTEXT_AS_GUARD = 1, QLIMIT = 2, IMPORTANCE_RECEIVER = 8, INSERT_SEND_RIGHT = 0x10,
           STRICT = 0x20, IMMOVABLE_RECEIVE = 0x80, REPLY_PORT = 0x1000, ENFORCE_REPLY_PORT = 0x2000 };
    if (args[0] != DARWIN_TASK_SELF) return DARWIN_MACH_SEND_INVALID_DEST;
    uint32_t options[2];
    if (guest_copy_in(memory, args[1], options, sizeof(options)) ||
        guest_memory_prefix(memory, (GuestAddress){args[3]}, sizeof(uint32_t), GUEST_WRITE) != sizeof(uint32_t))
        return DARWIN_KERN_INVALID_ADDRESS;
    const uint32_t supported = CONTEXT_AS_GUARD | QLIMIT | IMPORTANCE_RECEIVER | INSERT_SEND_RIGHT |
                               STRICT | IMMOVABLE_RECEIVE | REPLY_PORT | ENFORCE_REPLY_PORT;
    if ((options[0] & ~supported) || ((options[0] & QLIMIT) && options[1] > 1024))
        return DARWIN_KERN_NOT_SUPPORTED;
    uint32_t name = darwin_receive_port(state, options[0], options[0] & QLIMIT ? options[1] : 5,
                                        options[0] & CONTEXT_AS_GUARD ? args[2] : 0);
    if (!name) return DARWIN_KERN_NO_SPACE;
    return guest_copy_out(memory, args[3], &name, sizeof(name)) ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
}

static DarwinPort *darwin_port(DarwinAbiState *state, uint32_t name) {
    if (name) {
        for (size_t i = 0; i < sizeof(state->ports) / sizeof(state->ports[0]); ++i)
            if (state->ports[i].name == name) return &state->ports[i];
    }
    return NULL;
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
    if (port && port->kind == DARWIN_PORT_THREAD) *port = (DarwinPort){0};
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
    case DARWIN_HOST_SELF: return &state->host_refs;
    case DARWIN_SYSTEM_CLOCK: case DARWIN_CALENDAR_CLOCK:
        return &state->clock_refs[name - DARWIN_SYSTEM_CLOCK];
    default: return NULL;
    }
}

static int darwin_port_type(const GuestMemory *memory, DarwinAbiState *state, const uint64_t args[8]) {
    enum { TYPE_SEND = 1u << 16, TYPE_RECEIVE = 1u << 17 };
    if (args[0] != DARWIN_TASK_SELF) return DARWIN_MACH_SEND_INVALID_DEST;
    uint32_t name = (uint32_t)args[1];
    const DarwinPort *port = darwin_port(state, name);
    const uint32_t *refs = darwin_system_send_refs(state, name);
    uint32_t type = 0;
    if (port) {
        if (port->kind == DARWIN_PORT_RECEIVE) type |= TYPE_RECEIVE;
        if (port->send_refs) type |= TYPE_SEND;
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
    if (args[2] == 1 && delta == -1 && port && port->kind == DARWIN_PORT_RECEIVE && !(port->options & 1)) {
        *port = (DarwinPort){0};
        return DARWIN_KERN_SUCCESS;
    }
    if (args[2] == 0 && *refs) {
        int64_t total = (int64_t)*refs + delta;
        if (total < 0 || total > UINT16_MAX) return DARWIN_KERN_INVALID_ARGUMENT;
        *refs = (uint32_t)total;
        if (port && port->kind != DARWIN_PORT_RECEIVE && !*refs) {
            while (port->waiters) darwin_semaphore_finish(port, DARWIN_KERN_TERMINATED);
            if (port->endpoint && darwin->service_release) darwin->service_release(port->endpoint);
            *port = (DarwinPort){0};
        }
        return DARWIN_KERN_SUCCESS;
    }
    return DARWIN_KERN_NOT_SUPPORTED;
}

static int darwin_semaphore_trap(const DarwinHost *darwin, DarwinAbiState *state,
                                 int64_t number, const uint64_t args[8]) {
    DarwinPort *port = darwin_port(state, (uint32_t)args[0]);
    if (!port || port->kind != DARWIN_PORT_SEMAPHORE) return DARWIN_KERN_INVALID_NAME;
    if (number == -33) {
        if (port->waiters) darwin_semaphore_finish(port, DARWIN_KERN_SUCCESS);
        else if (port->count == INT32_MAX) return DARWIN_KERN_NO_SPACE;
        else ++port->count;
        return DARWIN_KERN_SUCCESS;
    }

    int64_t deadline = -1;
    if (number == -38) {
        if (args[1] > UINT32_MAX || args[2] >= 1000000000) return DARWIN_KERN_INVALID_ARGUMENT;
        int64_t duration = (int64_t)args[1] * 1000000000 + (int64_t)args[2];
        int64_t now = kernel_clock_monotonic_ns();
        deadline = now > INT64_MAX - duration ? INT64_MAX : now + duration;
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
    darwin->unlock_before_wait();
    int status = kernel_blocker_wait_interruptible(&wait.blocker, deadline);
    darwin->lock_after_wait();
    if (wait.result < 0) {
        DarwinSemaphoreWait **entry = &port->waiters;
        while (*entry != &wait) entry = &(*entry)->next;
        *entry = wait.next;
        wait.result = status == -LINUX_ETIMEDOUT ? DARWIN_KERN_OPERATION_TIMED_OUT : DARWIN_KERN_ABORTED;
    }
    kernel_blocker_destroy(&wait.blocker);
    return wait.result;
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

static int darwin_semaphore_create(const GuestMemory *memory, DarwinAbiState *state, uint64_t address,
                                   uint32_t local, uint32_t sent, uint32_t capacity) {
    if (sent != sizeof(DarwinSemaphoreRequest) || capacity < sizeof(DarwinMachPortReply))
        return DARWIN_KERN_INVALID_ARGUMENT;
    DarwinSemaphoreRequest request;
    if (guest_copy_in(memory, address, &request, sizeof(request)) ||
        guest_memory_prefix(memory, (GuestAddress){address}, sizeof(DarwinMachPortReply), GUEST_WRITE) !=
            sizeof(DarwinMachPortReply)) return DARWIN_KERN_INVALID_ADDRESS;
    if (request.policy || request.value < 0) return DARWIN_KERN_INVALID_ARGUMENT;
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
    return DARWIN_KERN_SUCCESS;
}

static int darwin_host_priority_rpc(const GuestMemory *memory, const DarwinHost *darwin, uint64_t address,
                                    uint32_t local, uint32_t sent, uint32_t capacity) {
    if (sent != sizeof(DarwinHostInfoRequest) || capacity < sizeof(DarwinHostPriorityReply))
        return DARWIN_KERN_INVALID_ARGUMENT;
    DarwinHostInfoRequest request;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return DARWIN_KERN_INVALID_ADDRESS;
    if (request.flavor != 5 || request.count < 8 || !darwin->host_priorities)
        return DARWIN_KERN_NOT_SUPPORTED;

    DarwinHostPriorityReply reply = {
        .header = {.bits = 18u << 8, .size = offsetof(DarwinHostPriorityReply, trailer_type),
                   .local_port = local, .id = 300},
        .count = 8, .trailer_size = 8,
    };
    memcpy(reply.ndr, request.ndr, sizeof(reply.ndr));
    if (darwin->host_priorities(reply.priorities)) return DARWIN_KERN_NOT_SUPPORTED;
    return guest_copy_out(memory, address, &reply, sizeof(reply)) ?
           DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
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

static int darwin_host_special_port(const GuestMemory *memory, DarwinAbiState *state, uint64_t address,
                                    uint32_t local, uint32_t sent, uint32_t capacity) {
    DarwinHostInfoRequest request;
    if (sent != sizeof(request) || capacity < sizeof(DarwinMachPortReply))
        return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return DARWIN_KERN_INVALID_ADDRESS;
    if (request.flavor != -1 || request.count != 1) return DARWIN_KERN_NOT_SUPPORTED; // local HOST_PORT
    if (state->host_refs == UINT16_MAX) return DARWIN_KERN_NO_SPACE;
    int result = darwin_port_reply(memory, address, local, DARWIN_HOST_SELF, 512);
    if (!result) ++state->host_refs;
    return result;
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

static int darwin_task_special_port(const GuestMemory *memory, DarwinAbiState *state, uint64_t address,
                                    uint32_t local, uint32_t sent, uint32_t capacity) {
    if (sent != sizeof(DarwinMachIntRequest) || capacity < sizeof(DarwinMachPortReply))
        return DARWIN_KERN_INVALID_ARGUMENT;
    DarwinMachIntRequest request;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return DARWIN_KERN_INVALID_ADDRESS;
    if (request.value == 10) // TASK_DEBUG_CONTROL_PORT has no debugger attached to this guest
        return darwin_port_reply(memory, address, local, DARWIN_MACH_PORT_NULL, 3509);
    if (request.value != 4) return DARWIN_KERN_NOT_SUPPORTED; // TASK_BOOTSTRAP_PORT
    if (state->bootstrap_refs == UINT16_MAX) return DARWIN_KERN_NO_SPACE;
    int result = darwin_port_reply(memory, address, local, DARWIN_BOOTSTRAP, 3509);
    if (!result) ++state->bootstrap_refs;
    return result;
}

static uint64_t darwin_process_identity(KernelProcessTable *table, int32_t pid) {
    KernelSignalTarget target;
    if (table && !kernel_ptable_thread_target(table, pid, pid, &target)) return target.identity;
    return (uint32_t)pid;
}

static uint32_t darwin_pid_version(uint64_t identity) {
    return identity ? (uint32_t)((identity - 1) % INT32_MAX) + 1 : 0;
}

static int darwin_activity_ids(KernelTask *task, const uint64_t args[8]) {
    DarwinAbiState *state = &task->process->darwin;
    if (args[0] != DARWIN_TASK_SELF) return DARWIN_MACH_SEND_INVALID_DEST;
    if (!args[1] || args[1] > UINT32_MAX - state->last_activity_id) return DARWIN_KERN_INVALID_ARGUMENT;
    uint32_t version = darwin_pid_version(darwin_process_identity(kernel_cred_table(task->process), task->process->pid));
    uint64_t first = ((uint64_t)version << 32) | (state->last_activity_id + 1);
    if (guest_copy_out(task->process->memory, args[2], &first, sizeof(first))) return DARWIN_KERN_INVALID_ADDRESS;
    state->last_activity_id += (uint32_t)args[1];
    return DARWIN_KERN_SUCCESS;
}

static int darwin_task_info(KernelTask *task, uint64_t address, uint32_t local, uint32_t sent, uint32_t capacity) {
    const GuestMemory *memory = task->process->memory;
    DarwinHostInfoRequest request;
    if (sent != sizeof(request) || capacity < sizeof(DarwinTaskAuditReply))
        return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return DARWIN_KERN_INVALID_ADDRESS;
    if (request.flavor != 15 || request.count < 8) return DARWIN_KERN_NOT_SUPPORTED; // TASK_AUDIT_TOKEN

    uint32_t pid = (uint32_t)kernel_getpid(task);
    KernelProcessTable *table = kernel_cred_table(task->process);
    uint32_t version = darwin_pid_version(darwin_process_identity(table, task->process->pid));
    DarwinTaskAuditReply reply = {
        .header = {.bits = 18u << 8, .size = offsetof(DarwinTaskAuditReply, trailer_type),
                   .local_port = local, .id = 3505},
        .ndr = {[4] = 1}, .count = 8, .trailer_size = 8,
        // This token identifies the guest process inside VMIA. Native services use the
        // audit trailer supplied by the host kernel for the client of their own port.
        .token = {UINT32_MAX, (uint32_t)kernel_sys_getid(task, KERNEL_GETEUID),
                  (uint32_t)kernel_sys_getid(task, KERNEL_GETEGID),
                  (uint32_t)kernel_sys_getid(task, KERNEL_GETUID),
                  (uint32_t)kernel_sys_getid(task, KERNEL_GETGID), pid, 0, version},
    };
    return guest_copy_out(memory, address, &reply, sizeof(reply)) ?
           DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
}

static int64_t darwin_proc_info(KernelTask *task, const uint64_t args[6]) {
    // PROC_INFO_CALL_PIDINFO / PROC_PIDUNIQIDENTIFIERINFO for the calling process.
    if (args[0] != 2 || args[2] != 17) return -LINUX_ENOSYS;
    if (args[1] != (uint64_t)kernel_getpid(task)) return -LINUX_ESRCH;
    if (args[5] < sizeof(DarwinProcUniqueInfo)) return -LINUX_ENOMEM;
    KernelProcessTable *table = kernel_cred_table(task->process);
    int32_t pid = task->process->pid;
    int32_t parent = table ? kernel_ptable_parent(table, pid) : 0;
    DarwinProcUniqueInfo info = {.identity = darwin_process_identity(table, pid)};
    if (parent > 0) info.parent_identity = darwin_process_identity(table, parent);
    info.version = (int32_t)darwin_pid_version(info.identity);
    info.parent_version = (int32_t)darwin_pid_version(info.parent_identity);
    memcpy(info.executable_uuid, task->process->darwin.executable_uuid, sizeof(info.executable_uuid));
    int error = guest_copy_out(task->process->memory, args[4], &info, sizeof(info));
    return error ? error : (int64_t)sizeof(info);
}

// Give the VMIA port table ownership of a host send right. Guest references share that right.
static DarwinPort *darwin_import_service(DarwinAbiState *state, const DarwinHost *darwin,
                                         enum DarwinDisplayService service, uint32_t endpoint) {
    for (size_t i = 0; i < sizeof(state->ports) / sizeof(state->ports[0]); ++i) {
        DarwinPort *port = &state->ports[i];
        if (port->kind != DARWIN_PORT_SERVICE || port->endpoint != endpoint || port->service != service)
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
    port->service = service;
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

static int darwin_bootstrap_rpc(KernelTask *task, const DarwinHost *darwin, uint64_t address,
                               DarwinPort *reply, uint32_t sent, uint32_t capacity) {
    const GuestMemory *memory = task->process->memory;
    DarwinAbiState *state = &task->process->darwin;
    unsigned char message[DARWIN_BOOTSTRAP_MESSAGE_MAX];
    if (sent > sizeof(message)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, address, message, sent)) return DARWIN_KERN_INVALID_ADDRESS;
    enum DarwinDisplayService service;
    if (!darwin_bootstrap_lookup_request(message, sent, DARWIN_BOOTSTRAP, &service))
        return DARWIN_KERN_NOT_SUPPORTED;

    uint32_t endpoint = 0;
    int status = DARWIN_BOOTSTRAP_UNKNOWN_SERVICE;
    if (service && darwin->display_service_lookup && darwin->service_release)
        status = darwin->display_service_lookup(service, &endpoint);
    DarwinPort *port = NULL;
    if (!status) {
        port = darwin_import_service(state, darwin, service, endpoint);
        if (!port) return DARWIN_KERN_NO_SPACE;
    }
    uint32_t pid = (uint32_t)kernel_getpid(task);
    uint32_t version = darwin_pid_version(darwin_process_identity(kernel_cred_table(task->process), task->process->pid));
    size_t size = darwin_bootstrap_lookup_reply(message, reply->name, reply->sequence, pid, version,
                                               port ? port->name : DARWIN_MACH_PORT_NULL, status);
    int result = capacity < size ? 0x10004004 : // MACH_RCV_TOO_LARGE
                 guest_copy_out(memory, address, message, size) ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
    if (!result) ++reply->sequence;
    if (port) darwin_finish_import(port, darwin, result);
    return result;
}

static int darwin_windowserver_connect(KernelTask *task, const DarwinHost *darwin, uint64_t address,
                                       const DarwinPort *server, uint32_t local, uint32_t sent, uint32_t capacity) {
    if (sent != sizeof(DarwinMachHeader) || capacity < sizeof(DarwinMachPortReply))
        return DARWIN_KERN_INVALID_ARGUMENT;
    if (!darwin->windowserver_connect || !darwin->service_release) return DARWIN_KERN_NOT_SUPPORTED;
    uint32_t endpoint = 0;
    int result = darwin->windowserver_connect(server->endpoint, &endpoint);
    if (result) return result;
    DarwinPort *port = darwin_import_service(&task->process->darwin, darwin,
                                             DARWIN_DISPLAY_WINDOWSERVER_CONNECTION, endpoint);
    if (!port) return DARWIN_KERN_NO_SPACE;
    result = darwin_port_reply(task->process->memory, address, local, port->name, DARWIN_WINDOWSERVER_CONNECT + 100);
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

static int darwin_restartable_rpc(KernelTask *task, uint64_t address, uint32_t local, uint32_t id,
                                  uint32_t sent, uint32_t capacity) {
    const KernelProcess *process = task->process;
    DarwinAbiState *state = &task->process->darwin;
    if (process->tasks != task || task->next_task) return DARWIN_KERN_NOT_SUPPORTED;
    if (capacity < sizeof(DarwinMachStatusReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    DarwinRestartableRange ranges[sizeof(state->restartable) / sizeof(state->restartable[0])];
    uint32_t count = 0;
    if (id == 8000) {
        if (sent < sizeof(DarwinRestartableRequest)) return DARWIN_KERN_INVALID_ARGUMENT;
        if (state->restartable_count) return DARWIN_KERN_NOT_SUPPORTED;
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
    // With a single guest thread there are no other PCs to reset on synchronization.
    DarwinMachStatusReply reply = {
        .header = {.bits = 18u << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                   .local_port = local, .id = (int32_t)id + 100},
        .ndr = {[4] = 1}, .trailer_size = 8,
    };
    if (guest_copy_out(process->memory, address, &reply, sizeof(reply)))
        return DARWIN_KERN_INVALID_ADDRESS;
    if (count) {
        memcpy(state->restartable, ranges, count * sizeof(ranges[0]));
        state->restartable_count = count;
    }
    return DARWIN_KERN_SUCCESS;
}

static int darwin_mach_rpc(KernelTask *task, const DarwinHost *darwin, const uint64_t args[8]) {
    const GuestMemory *memory = task->process->memory;
    DarwinAbiState *state = &task->process->darwin;
    const uint32_t local = (uint32_t)(args[3] >> 32), receive = (uint32_t)(args[5] >> 32);
    const uint32_t destination = (uint32_t)args[3], id = (uint32_t)(args[4] >> 32);
    const uint32_t sent = (uint32_t)(args[2] >> 32), capacity = (uint32_t)args[6];
    DarwinPort *reply = darwin_port(state, local);
    if ((args[1] & 3) != 3 || !reply || reply->kind != DARWIN_PORT_RECEIVE || local != receive)
        return DARWIN_KERN_NOT_SUPPORTED;
    if (destination == DARWIN_BOOTSTRAP && state->bootstrap_refs && id == DARWIN_BOOTSTRAP_LOOKUP &&
        !(args[1] & UINT64_C(0x100000000)) && (uint32_t)args[5] == 1)
        return darwin_bootstrap_rpc(task, darwin, args[0], reply, sent, capacity);
    if (id == DARWIN_WINDOWSERVER_CONNECT && !(args[1] & UINT64_C(0x100000000)) && !(uint32_t)args[5]) {
        const DarwinPort *server = darwin_port(state, destination);
        if (server && server->kind == DARWIN_PORT_SERVICE && server->service == DARWIN_DISPLAY_WINDOWSERVER_ACTIVE &&
            server->send_refs)
            return darwin_windowserver_connect(task, darwin, args[0], server, local, sent, capacity);
    }
    if (destination == DARWIN_TASK_SELF && id == 3405)
        return darwin_task_info(task, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3409)
        return darwin_task_special_port(memory, state, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3418)
        return darwin_semaphore_create(memory, state, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && (id == 8000 || id == 8001))
        return darwin_restartable_rpc(task, args[0], local, id, sent, capacity);
    if (destination == DARWIN_HOST_SELF && state->host_refs) {
        if (id == 200) return darwin_host_priority_rpc(memory, darwin, args[0], local, sent, capacity);
        if (id == 206) return darwin_host_clock_rpc(memory, state, args[0], local, sent, capacity);
        if (id == 412) return darwin_host_special_port(memory, state, args[0], local, sent, capacity);
        return DARWIN_KERN_NOT_SUPPORTED;
    }
    if (destination >= DARWIN_SYSTEM_CLOCK && destination <= DARWIN_CALENDAR_CLOCK &&
        state->clock_refs[destination - DARWIN_SYSTEM_CLOCK]) {
        if (id == 1000) return darwin_clock_time_rpc(memory, args[0], destination, local, sent, capacity);
        return DARWIN_KERN_NOT_SUPPORTED;
    }
    return DARWIN_MACH_SEND_INVALID_DEST;
}

static int64_t darwin_mach_unmap(KernelTask *task, const GuestHost *host, uint64_t start, uint64_t size) {
    if (!size) return 0;
    GuestSyscall call = {.number = 215, .args = {start, size}};
    return linux_aarch64_syscall(task, host, &call).value;
}

static int darwin_mach_vm(KernelTask *task, const GuestHost *host, int64_t number, const uint64_t args[6]) {
    const GuestMemory *memory = task->process->memory;
    if (args[0] != DARWIN_TASK_SELF) return DARWIN_MACH_SEND_INVALID_DEST;
    const uint64_t mask = memory->page_size - 1;
    GuestSyscall call = {0};
    if (number == -10 || number == -15) { // mach_vm_allocate and anonymous mach_vm_map
        uint32_t flags = (uint32_t)args[number == -10 ? 3 : 4] & ~(uint32_t)DARWIN_VM_ALIAS_MASK;
        uint64_t protection = number == -10 ? DARWIN_PROT_DEFAULT : args[5];
        uint64_t alignment_mask = number == -10 || args[3] < mask ? mask : args[3];
        uint64_t address;
        if ((flags & ~(uint32_t)DARWIN_VM_FLAGS_RANDOM_ADDR) != DARWIN_VM_FLAGS_ANYWHERE)
            return DARWIN_KERN_NOT_SUPPORTED;
        if ((protection & ~(uint64_t)DARWIN_PROT_ALL) || !args[2] || args[2] > INT64_MAX - mask ||
            alignment_mask > INT64_MAX || ((alignment_mask + 1) & alignment_mask))
            return DARWIN_KERN_INVALID_ARGUMENT;
        if (guest_copy_in(memory, args[1], &address, sizeof(address)) ||
            guest_memory_prefix(memory, (GuestAddress){args[1]}, sizeof(address), GUEST_WRITE) != sizeof(address))
            return DARWIN_KERN_INVALID_ADDRESS;
        const uint64_t length = (args[2] + mask) & ~mask;
        const uint64_t padding = alignment_mask - mask;
        if (length > INT64_MAX - padding) return DARWIN_KERN_NO_SPACE;
        const uint64_t reservation = length + padding;
        const uint64_t hint = flags & DARWIN_VM_FLAGS_RANDOM_ADDR ? 0 : address & ~alignment_mask;
        call = (GuestSyscall){.number = 222,
                              .args = {hint, reservation, protection, 2 | LINUX_MAP_ANONYMOUS, UINT64_MAX, 0}};
        int64_t mapped = linux_aarch64_syscall(task, host, &call).value;
        if (mapped < 0) return DARWIN_KERN_NO_SPACE;
        const uint64_t start = (uint64_t)mapped;
        address = (start + alignment_mask) & ~alignment_mask;
        const uint64_t before = address - start, after = padding - before;
        if (darwin_mach_unmap(task, host, start, before)) {
            darwin_mach_unmap(task, host, start, reservation);
            return DARWIN_KERN_NO_SPACE;
        }
        if (darwin_mach_unmap(task, host, address + length, after)) {
            darwin_mach_unmap(task, host, address, length + after);
            return DARWIN_KERN_NO_SPACE;
        }
        if (!guest_copy_out(memory, args[1], &address, sizeof(address))) return DARWIN_KERN_SUCCESS;
        darwin_mach_unmap(task, host, address, length);
        return DARWIN_KERN_INVALID_ADDRESS;
    }

    if (number == -14 && (args[3] || (args[4] & ~(uint64_t)DARWIN_PROT_ALL))) return DARWIN_KERN_NOT_SUPPORTED;
    if (!args[2]) return DARWIN_KERN_SUCCESS;
    uint64_t prefix = args[1] & mask;
    if (args[2] > UINT64_MAX - prefix) return DARWIN_KERN_INVALID_ADDRESS;
    call = (GuestSyscall){.number = number == -12 ? 215 : 226,
                          .args = {args[1] - prefix, args[2] + prefix, args[4]}};
    int64_t result = linux_aarch64_syscall(task, host, &call).value;
    if (result == 0) return DARWIN_KERN_SUCCESS;
    return result == -LINUX_EACCES ? DARWIN_KERN_PROTECTION_FAILURE : DARWIN_KERN_INVALID_ADDRESS;
}

// Only publish system-image properties used by the loader. Boot arguments belong to the
// guest instance, and an instance started here has none.
static int darwin_sysctl(const DarwinHost *darwin, const GuestMemory *memory, const uint64_t args[6]) {
    static const char *const supported[] = {
        "kern.bootargs", "kern.osrelease", "kern.osversion", "hw.pagesize",
    };
    int mib[DARWIN_CTL_MAXNAME];
    size_t count = (size_t)args[1];
    if (!count || count > DARWIN_CTL_MAXNAME) return -LINUX_EINVAL;
    if (guest_copy_in(memory, args[0], mib, count * sizeof(*mib))) return -LINUX_EFAULT;
    uint8_t output[256] = {0};
    size_t length = 0;
    int lookup = count == 2 && mib[0] == 0 && mib[1] == 3; // sysctlnametomib
    char name[64] = {0};
    if (lookup) {
        if (!args[5] || args[5] >= sizeof(name)) return -LINUX_EINVAL;
        if (guest_copy_in(memory, args[4], name, (size_t)args[5])) return -LINUX_EFAULT;
    }
    for (size_t i = 0; i < sizeof(supported) / sizeof(supported[0]); ++i) {
        if (lookup && strcmp(name, supported[i])) continue;
        int candidate[DARWIN_CTL_MAXNAME];
        size_t size = DARWIN_CTL_MAXNAME;
        if (!darwin->sysctl_mib || darwin->sysctl_mib(supported[i], candidate, &size)) continue;
        if (lookup) {
            length = size * sizeof(*candidate);
            memcpy(output, candidate, length);
            break;
        }
        if (count != size || memcmp(mib, candidate, size * sizeof(*mib))) continue;
        if (args[4]) return -LINUX_EPERM;
        if (i == 0) {
            length = 1;
        } else if (i == 3) {
            int page_size = (int)memory->page_size;
            length = sizeof(page_size);
            memcpy(output, &page_size, length);
        } else {
            length = sizeof(output);
            if (!darwin->sysctl_read) return -LINUX_ENOSYS;
            int error = darwin->sysctl_read(supported[i], output, &length);
            if (error) return error;
        }
        break;
    }
    if (!length) return -LINUX_ENOENT;
    if (!args[3]) return args[2] ? -LINUX_EFAULT : 0;
    size_t capacity = 0;
    if (args[2] && guest_copy_in(memory, args[3], &capacity, sizeof(capacity))) return -LINUX_EFAULT;
    size_t used = args[2] && capacity < length ? capacity : length;
    if ((args[2] && guest_copy_out(memory, args[2], output, used)) ||
        guest_copy_out(memory, args[3], &used, sizeof(used)))
        return -LINUX_EFAULT;
    return used < length ? -LINUX_ENOMEM : 0;
}

GuestSyscallResult kernel_darwin_syscall(KernelTask *task, const GuestHost *host,
                                        const DarwinHost *darwin,
                                        int64_t number, const uint64_t args[8], uint64_t *tls,
                                        DarwinThreadStart *continuation) {
    const GuestMemory *memory = task->process->memory;
    DarwinAbiState *state = &task->process->darwin;
    GuestSyscall call = {0};
    memcpy(call.args, args, sizeof(call.args));
    GuestSyscallResult result = {.value = -LINUX_ENOSYS};
    switch (number) {
    case -28: result.value = DARWIN_TASK_SELF; break;
    case -24: result.value = darwin_port_construct(memory, state, call.args); break;
    case -26: result.value = darwin_receive_port(state, 0, 5, 0); break;
    case -27:
        result.value = task->darwin.self_port ? task->darwin.self_port : DARWIN_THREAD_SELF;
        break;
    case -29:
        result.value = DARWIN_MACH_PORT_NULL;
        if (state->host_refs < UINT16_MAX) {
            ++state->host_refs;
            result.value = DARWIN_HOST_SELF;
        }
        break;
    case -18: {
        const uint64_t drop[] = {args[0], args[1], 0, UINT32_MAX, 0, 0};
        result.value = darwin_port_mod_refs(state, darwin, drop);
        break;
    }
    case -19:
        result.value = darwin_port_mod_refs(state, darwin, call.args);
        if (!result.value && args[1] == task->darwin.special_reply_port && args[2] == 1)
            task->darwin.special_reply_port = 0;
        break;
    case -33: case -36: case -38:
        result.value = darwin_semaphore_trap(darwin, state, number, args);
        break;
    case -43: result.value = darwin_activity_ids(task, args); break;
    case -47: result.value = darwin_mach_rpc(task, darwin, args); break;
    case -50:
        if (!task->darwin.special_reply_port)
            task->darwin.special_reply_port = darwin_receive_port(state, 0, 1, 0);
        result.value = task->darwin.special_reply_port;
        break;
    case -70: result.value = darwin_task_voucher(memory, state, args); break;
    case -76: result.value = darwin_port_type(memory, state, args); break;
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
    case -10: case -12: case -14: case -15:
        result.value = darwin_mach_vm(task, host, number, call.args);
        break;
    case 1: call.number = 94; break;           // exit
    case 3: case 396: call.number = 63; break; // read, read_nocancel
    case 4: case 397: call.number = 64; break; // write, write_nocancel
    case 5: case 398:                          // open, open_nocancel
        call.args[3] = call.args[2];
        call.args[2] = call.args[1];
        call.args[1] = call.args[0];
        call.args[0] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        result.value = darwin_open(task, host, &call);
        call.number = 0;
        break;
    case 463: case 464:                        // openat, openat_nocancel
        if ((int)call.args[0] == DARWIN_AT_FDCWD) call.args[0] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        result.value = darwin_open(task, host, &call);
        call.number = 0;
        break;
    case 6: case 399: call.number = 57; break; // close, close_nocancel
    case 20: call.number = 172; break;         // getpid
    case 24: call.number = 174; break;         // getuid
    case 25: call.number = 175; break;         // geteuid
    case 33: // access
        call.args[2] = call.args[1];
        call.args[1] = call.args[0];
        call.args[0] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        call.number = 48;
        break;
    case 39: call.number = 173; break;         // getppid
    case 41: call.number = 23; break;          // dup
    case 58:                                 // readlink
        call.args[3] = call.args[2];
        call.args[2] = call.args[1];
        call.args[1] = call.args[0];
        call.args[0] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        call.number = 78;
        break;
    case 59: call.number = 221; break;         // execve
    case 73: call.number = 215; break;         // munmap
    case 74: call.number = 226; break;         // mprotect
    case 81:                                 // getpgrp
        call.args[0] = 0;
        call.number = 155;                   // getpgid(0)
        break;
    case 90:                                 // dup2
        if ((int)call.args[0] == (int)call.args[1]) {
            result.value = guest_fd_get_flags(host->files, (int)call.args[0]);
            if (result.value >= 0) result.value = (int)call.args[0];
        } else {
            call.args[2] = 0;
            call.number = 24;                // dup3
        }
        break;
    case 92: case 406:                        // fcntl, fcntl_nocancel
        if (call.args[1] == DARWIN_F_GETPATH) {
            result.value = darwin_getpath(host, memory, call.args);
        } else if (call.args[1] == DARWIN_F_ADDFILESIGS_RETURN && darwin->register_signature) {
            result.value = darwin->register_signature(memory, (int)call.args[0], call.args[2]);
        } else if (call.args[1] <= 2) {        // F_DUPFD, F_GETFD, F_SETFD
            call.number = 25;
        }
        break;
    case 153: case 414: call.number = 67; break; // pread, pread_nocancel
    case 197: result.value = darwin_mmap(task, host, &call); break;
    case 199: call.number = 62; break;         // lseek
    case 202: result.value = darwin_sysctl(darwin, memory, call.args); break;
    case 242: {                               // fsctl
        if (args[1] != DARWIN_FSCTL_ROOT_DEVICE_STATUS || args[3] || !darwin->root_device_status) break;
        char path[2];
        result.value = guest_copy_string(memory, args[0], path, sizeof(path));
        if (result.value == -LINUX_ENAMETOOLONG || (!result.value && strcmp(path, "/")))
            result.value = -LINUX_EOPNOTSUPP;
        if (result.value) break;
        uint64_t status;
        result.value = darwin->root_device_status(&status);
        if (!result.value) result.value = guest_copy_out(memory, args[2], &status, sizeof(status));
        break;
    }
    case 294: // shared_region_check_np
        // dyld has finished page-in linking. This backend does not offer that operation.
        if (call.args[0] == UINT64_MAX) result.value = 0;
        else if (!state->shared_cache_base) result.value = -LINUX_ENOMEM;
        else if (!call.args[0]) result.value = -LINUX_ENOTSUP;
        else result.value = guest_copy_out(memory, call.args[0], &state->shared_cache_base, sizeof(state->shared_cache_base));
        break;
    case 536: // shared_region_map_and_slide_2_np
        if (darwin->map_shared_cache)
            result.value = darwin->map_shared_cache(task->process->memory, call.args, &state->shared_cache_base);
        break;
    case 336: result.value = darwin_proc_info(task, call.args); break;
    case 338: case 339: case 340: case 470:
        result.value = darwin_stat(host, memory, call.args, number);
        break;
    case 345: result.value = darwin_statfs(host, memory, args[0], args[1]); break;
    case 372: result.value = kernel_gettid(task); break;
    case 366: case 367: case 368: case 374: case 478:
        result.value = kernel_darwin_workqueue(task, host, darwin, number, args, continuation);
        break;
    case 500: result.value = darwin_entropy(darwin, memory, call.args[0], call.args[1]); break;
    case 0x80000000:                           // ARM64 thread_set_tsd_base
        if (args[3] == 2) {
            *tls = args[0];
            result.value = 0;
        }
        break;
    default: break;
    }
    if (call.number) result = linux_aarch64_syscall(task, host, &call);
    return result;
}

void kernel_darwin_reset(DarwinAbiState *state, const DarwinHost *darwin) {
    if (darwin->service_release) {
        for (size_t i = 0; i < sizeof(state->ports) / sizeof(state->ports[0]); ++i)
            if (state->ports[i].endpoint) darwin->service_release(state->ports[i].endpoint);
    }
    *state = (DarwinAbiState){0};
}

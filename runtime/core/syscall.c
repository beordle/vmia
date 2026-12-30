#include "guest.h"
#include "abi/guest_abi.h"
#include "abi_wire.h"
#include "core/task/clock.h"
#include "core/host_sync.h"
#include "linux_errno.h"
#include "core/event/epoll.h"
#include "core/event/futex.h"
#include "core/perf/perf.h"
#include "core/instance/instance.h"
#include "core/event/wake_wait.h"
#include "core/ipc/mqueue.h"
#include "core/ipc/sysvipc.h"
#include "core/mm/mm.h"
#include "core/fs/mount_space.h"
#include "net/identity.h"
#include "core/net/socket.h"
#include "core/task/policy.h"
#include "core/task/sys_cred.h"
#include "core/fd/sys_file.h"
#include "sys_misc.h"
#include "core/task/sys_sched.h"
#include "core/sched/sched.h"
#include "core/task/sys_process.h"
#include "core/task/timer.h"
#include "core/task/sys_task.h"
#include "core/task/sys_signal.h"
#include "core/syscall_aarch32.h"
#include "core/syscall_ia32.h"
#include "core/task/pidfd.h"
#include "core/task/signalfd.h"
#include "syscall_table.h"
#include "core/task/vfork.h"
#include "core/task/task.h"
#include "core/task/call_memory.h"
#include "core/task/seccomp.h"
#include "core/task/membarrier.h"
#include "core/task/syscall_user_dispatch.h"
#include "core/task/observe.h"
#include "core/task/ptrace.h"
#include "core/task/remote.h"

#include <stdatomic.h>
#include <stdio.h>
#include <assert.h>
#include <stdlib.h>
#include <string.h>

enum {
    LINUX_F_DUPFD = 0,
    LINUX_F_GETFD = 1,
    LINUX_F_SETFD = 2,
    LINUX_F_GETFL = 3,
    LINUX_F_SETFL = 4,
    LINUX_F_DUPFD_CLOEXEC = 1030,
};

// The process's descriptors and file state, its sockets and its worker's tables (KernelProcess).
static inline KernelFiles *files_of(const KernelTask *task) { return kernel_task_files(task); }

static inline GuestFdTable *table_of(const KernelTask *task) {
    KernelFiles *files = kernel_task_files(task);
    return files ? files->table : NULL;
}

static inline const GuestFdEventOps *events_of(const KernelTask *task) {
    const Host *host = task->process->host;
    return host ? host->events : NULL;
}

// A worker without one of these tables has none of its calls.
static const HostMem no_mem;
static const HostTask no_tasks;

static inline const HostMem *mem_of(const KernelTask *task) {
    const Host *host = task->process->host;
    return host && host->mem ? host->mem : &no_mem;
}

static inline const HostTask *tasks_of(const KernelTask *task) {
    const Host *host = task->process->host;
    return host && host->task ? host->task : &no_tasks;
}

// A file call (core/fd/sys_file.h) on the process's files.
static int64_t file_call(KernelTask *task, KernelFileCall op, const uint64_t args[6]) {
    KernelFiles *files = files_of(task);
    return files ? kernel_files_operation(files, task->process->memory, op, args) : -LINUX_ENOSYS;
}

// A socket call (core/net/socket.h) over the process's descriptors.
static int64_t socket_call(KernelTask *task, KernelSocketCall op, const uint64_t args[6]) {
    const GuestSockets *sockets = task->process->sockets;
    if (!sockets) return -LINUX_ENOSYS;
    GuestSockets current = *sockets;
    current.files = table_of(task);
    current.kernel_files = files_of(task);
    return guest_socket_operation(&current, op, args);
}

// RLIMIT_MEMLOCK of the calling process as the locking calls take it (core/mm/mm.h): unlimited
// for a caller with CAP_IPC_LOCK, or where there is no process table to keep limits. The table's
// lock is a leaf: it is taken here under the memory's, which the locking calls hold.
static uint64_t memlock_limit(KernelTask *task) {
    enum { LINUX_RLIMIT_MEMLOCK = 8 };
    const KernelCredentials *cred = kernel_task_cred(task);
    KernelProcessTable *table = kernel_process_table(task->process);
    uint64_t limit[2];
    if (!table || (cred && kernel_cred_capable(cred, KERNEL_CAP_IPC_LOCK)) ||
        kernel_ptable_rlimit(table, task->process->pid, cred, 0, LINUX_RLIMIT_MEMLOCK, NULL, limit, 0, 0, 0))
        return MM_LOCK_UNLIMITED;
    return limit[0];
}

// A mapping made locked, by MAP_LOCKED or after mlockall(MCL_FUTURE), as Linux's do_mmap holds it
// to RLIMIT_MEMLOCK: EPERM for MAP_LOCKED where it is 0 (can_do_mlock), EAGAIN where the mapping
// would lock more than it lets (mlock_future_ok). 0 where it may be made.
static int64_t map_lock_check(KernelTask *task, const uint64_t args[6]) {
    enum { LINUX_MAP_LOCKED = 0x2000 };
    const GuestMemory *memory = task->process->memory;
    int asked = (args[3] & LINUX_MAP_LOCKED) != 0;
    if (!asked && !(memory->default_flags & GUEST_LOCKED)) return 0;
    uint64_t limit = memlock_limit(task), mask = memory->page_size - 1;
    if (asked && !limit) return -LINUX_EPERM;
    if (args[1] > UINT64_MAX - mask) return 0; // the mapping's own checks refuse it
    return mm_lock_future_ok(memory, (args[1] + mask) & ~mask, limit) ? 0 : -LINUX_EAGAIN;
}

// The mapping calls, the worker's (HostMem).
// mmap: of a file, what Linux's do_mmap asks of the open file first (kernel_files_map_check); a
// file whose mapping is anonymous memory (/dev/zero) maps as MAP_ANONYMOUS, private or shared.
static int64_t mmap_guest(KernelTask *task, const uint64_t args[6]) {
    const HostMem *mem = mem_of(task);
    if (!mem->map) return -LINUX_ENOSYS;
    int64_t locked = map_lock_check(task, args);
    if (locked) return locked;
    if (args[3] & LINUX_MAP_ANONYMOUS) return mem->map(task, args);
    int fd = (int)(uint32_t)args[4];
    int kind = kernel_files_map_check(files_of(task), fd, args[2], args[3]);
    if (kind < 0) return kind;
    if (kind) {
        const uint64_t anonymous[6] = {args[0], args[1], args[2], args[3] | LINUX_MAP_ANONYMOUS, (uint64_t)-1, 0};
        return mem->map(task, anonymous);
    }
    if (args[2] & mm_linux_prot_from_perms(GUEST_EXEC)) {
        int error = kernel_files_check_exec_map(files_of(task), fd);
        if (error) return error;
    }
    return mem->map(task, args);
}

static int64_t munmap_guest(KernelTask *task, uint64_t address, uint64_t size) {
    const HostMem *mem = mem_of(task);
    return mem->unmap ? mem->unmap(task, address, size) : -LINUX_ENOSYS;
}

static int64_t mprotect_guest(KernelTask *task, const uint64_t args[6]) {
    const HostMem *mem = mem_of(task);
    return mem->protect ? mem->protect(task, args[0], args[1], args[2]) : -LINUX_ENOSYS;
}

// mremap: a locked mapping that grows locks what it grows by, which RLIMIT_MEMLOCK holds as for a
// new locked mapping (Linux's vma_to_resize: EAGAIN). The arguments' own errors are the worker's.
static int64_t mremap_guest(KernelTask *task, const uint64_t args[6]) {
    const HostMem *mem = mem_of(task);
    if (!mem->remap) return -LINUX_ENOSYS;
    const GuestMemory *memory = task->process->memory;
    uint64_t old_size, new_size;
    unsigned permissions;
    if (!mm_validate_mremap(memory, args[0], args[1], args[2], args[3], args[4], &old_size, &new_size, &permissions) &&
        (permissions & GUEST_LOCKED) && new_size > old_size &&
        !mm_lock_future_ok(memory, new_size - old_size, memlock_limit(task)))
        return -LINUX_EAGAIN;
    return mem->remap(task, args);
}

static int64_t madvise_guest(KernelTask *task, const uint64_t args[6]) {
    const HostMem *mem = mem_of(task);
    return mem->advise ? mem->advise(task, args[0], args[1], args[2]) : -LINUX_ENOSYS;
}

static int64_t mincore_guest(KernelTask *task, const uint64_t args[6]) {
    const HostMem *mem = mem_of(task);
    return mem->mincore ? mem->mincore(task, args[0], args[1], args[2]) : -LINUX_ENOSYS;
}

static int64_t msync_guest(KernelTask *task, const uint64_t args[6]) {
    const HostMem *mem = mem_of(task);
    return mem->sync ? mem->sync(task, args[0], args[1], args[2]) : -LINUX_ENOSYS;
}

static int64_t brk_guest(KernelTask *task, const uint64_t args[6]) {
    const HostMem *mem = mem_of(task);
    return mem->brk ? (int64_t)mem->brk(task, args[0]) : -LINUX_ENOSYS;
}

// execve, the worker's (HostTask.execve). An inline child would leave the worker on exec: its
// filesystem context cannot yet follow it while other processes still share it here.
static int64_t execve_guest(KernelTask *task, const uint64_t args[6]) {
    KernelFiles *files = files_of(task);
    if (kernel_vfork_active(task->process) && files && files->fs->refs > 1) return -LINUX_ENOTSUP;
    const HostTask *tasks = tasks_of(task);
    return tasks->execve ? tasks->execve(task, args) : -LINUX_ENOSYS;
}

static int64_t arch_prctl_guest(KernelTask *task, const uint64_t args[6]) {
    // do_arch_prctl_common's CPUID codes, the same for every engine: CPUID always executes, as on a
    // CPU without CPUID faulting, which cannot turn it off (ENODEV). The FS and GS bases are the
    // engine's (HostTask.arch_prctl), and the registers the call returns with say so too.
    enum { ARCH_GET_CPUID = 0x1011, ARCH_SET_CPUID = 0x1012 };
    if (args[0] == ARCH_GET_CPUID) return 1;
    if (args[0] == ARCH_SET_CPUID) return args[1] ? 0 : -LINUX_ENODEV;
    const HostTask *tasks = tasks_of(task);
    int64_t result = tasks->arch_prctl ? tasks->arch_prctl(task, args[0], args[1]) : -LINUX_ENOSYS;
    const GuestAbi *abi = task->process->abi;
    if (!result && task->regs && abi->arch_prctl_done) abi->arch_prctl_done(task->regs, args[0]);
    return result;
}

// modify_ldt(func, ptr, bytecount), as Linux's arch/x86/kernel/ldt.c: the table is the host's
// (HostTask.modify_ldt), the checks of the call and guest memory core's. Its result is an int in
// the register's low half, not sign-extended (Linux's `return (unsigned int)ret`).
static int64_t modify_ldt_guest(KernelTask *task, const uint64_t args[6]) {
    enum { LDT_ENTRY_SIZE = 8, LDT_ENTRIES = 8192, READ = 0, WRITE_OLD = 1, READ_DEFAULT = 2, WRITE = 0x11 };
    const HostTask *tasks = tasks_of(task);
    const GuestMemory *memory = task->process->memory;
    int func = (int)(uint32_t)args[0];
    uint64_t ptr = args[1], count = args[2];
    int64_t result;
    if (!tasks->modify_ldt) result = -LINUX_ENOSYS;
    else if (func == READ) {
        if (count > LDT_ENTRY_SIZE * LDT_ENTRIES) count = LDT_ENTRY_SIZE * LDT_ENTRIES;
        unsigned char *table = count ? calloc(1, (size_t)count) : NULL; // what the table lacks reads as zeros
        int64_t have = count && !table ? -LINUX_ENOMEM : tasks->modify_ldt(task, NULL, 0, table, (size_t)count);
        if (have <= 0) result = have; // no table: 0, and nothing written
        else result = guest_copy_out(memory, ptr, table, (size_t)count) ? -LINUX_EFAULT : (int64_t)count;
        free(table);
    } else if (func == READ_DEFAULT) {
        static const unsigned char zeros[128];
        if (count > sizeof(zeros)) count = sizeof(zeros);
        result = guest_copy_out(memory, ptr, zeros, (size_t)count) ? -LINUX_EFAULT : (int64_t)count;
    } else if (func == WRITE_OLD || func == WRITE) {
        LinuxUserDesc desc;
        if (count != sizeof(desc)) result = -LINUX_EINVAL;
        else if (guest_copy_in(memory, ptr, &desc, sizeof(desc))) result = -LINUX_EFAULT;
        else result = tasks->modify_ldt(task, &desc, func == WRITE_OLD, NULL, 0);
    } else result = -LINUX_ENOSYS;
    return (int64_t)(uint32_t)result;
}

// getrlimit, setrlimit and prlimit64 (`args` as prlimit64's), the worker's where it keeps limits
// of its own (HostTask.prlimit): -ENOSYS otherwise.
static int64_t host_prlimit(KernelTask *task, const uint64_t args[6]) {
    const HostTask *tasks = tasks_of(task);
    return tasks->prlimit ? tasks->prlimit(task, args) : -LINUX_ENOSYS;
}

// mlock, munlock, mlock2, mlockall and munlockall: the arguments as Linux checks them, then core's
// marks on the process's memory (core/mm/mm.h, mm_lock), which the table holds for writing, held
// to the process's RLIMIT_MEMLOCK (memlock_limit).
enum { MLOCK, MUNLOCK, MLOCK2, MLOCKALL, MUNLOCKALL };
static int64_t lock_memory(KernelTask *task, int call, const uint64_t args[6]) {
    GuestMemory *memory = task->process->memory;
    enum { MLOCK_ONFAULT = 1 };
    switch (call) {
    case MLOCK2:
        if (args[2] & ~(uint64_t)MLOCK_ONFAULT) return -LINUX_EINVAL;
        return mm_lock(memory, args[0], args[1], MM_LOCK_CURRENT | (args[2] ? MM_LOCK_ONFAULT : 0),
                       memlock_limit(task));
    case MLOCK: return mm_lock(memory, args[0], args[1], MM_LOCK_CURRENT, memlock_limit(task));
    case MUNLOCK: return mm_lock(memory, args[0], args[1], 0, MM_LOCK_UNLIMITED);
    case MLOCKALL: {
        const uint64_t all = MM_LOCK_CURRENT | MM_LOCK_FUTURE | MM_LOCK_ONFAULT;
        if (!args[0] || (args[0] & ~all) || args[0] == MM_LOCK_ONFAULT) return -LINUX_EINVAL;
        return mm_lock_all(memory, args[0], memlock_limit(task));
    }
    default: return mm_lock_all(memory, 0, MM_LOCK_UNLIMITED);
    }
}

// pipe and pipe2: the instance's pipes (core/event/shared_pipe.h), in the process's descriptor table.
static int64_t pipe_call(KernelTask *task, uint64_t output, uint64_t flags) {
    Instance *instance = task->process->instance;
    if (!instance || !table_of(task)) return -LINUX_ENOSYS;
    return kernel_files_pipe(instance, table_of(task), task->process->memory, output, flags);
}

// timerfd_create, timerfd_settime and timerfd_gettime (core/event/epoll.h).
static int64_t timerfd_call(KernelTask *task, int call, const uint64_t args[6]) {
    if (!table_of(task)) return -LINUX_ENOSYS;
    const GuestMemory *memory = task->process->memory;
    switch (call) {
    case 0: return kernel_timerfd_create(table_of(task), (int)(uint32_t)args[0], (unsigned)args[1]);
    case 1: return kernel_timerfd_settime_guest(table_of(task), memory, args);
    default: return kernel_timerfd_gettime_guest(table_of(task), memory, args);
    }
}

// A call whose waits may park (core/event/park.h): until it waits it has done nothing a run again
// would not redo.
static int64_t socket_waits(KernelTask *task, KernelSocketCall op, const uint64_t args[6]) {
    int was_open = kernel_park_open(task);
    int64_t result = socket_call(task, op, args);
    kernel_park_close(task, was_open);
    return result;
}

// execve parks while the process's other threads end (kernel_exec_end_threads): it has prepared
// its program, which the park keeps, and changed nothing (refactor/35-exec-phases.md).
static int64_t execve_parking(KernelTask *task, const uint64_t args[6]) {
    int was_open = kernel_park_open(task);
    int64_t result = execve_guest(task, args);
    kernel_park_close(task, was_open);
    return result;
}

// nanosleep and clock_nanosleep (`clock_call`): core/'s (core/task/clock.c). They have done
// nothing when they wait, so they park.
// sched_yield: under a scheduler the thread gives the rest of its slice to the others it runs with
// (the worker ends the slice at the return, kernel_task_take_yield); with a host thread of its
// own, that thread yields the CPU.
static int64_t sched_yield_guest(KernelTask *task) {
    if (task->sched) {
        task->yield_slice = 1;
        kernel_sched_give_up(task->sched);
    }
    else host_thread_yield();
    return 0;
}

static int64_t sleep_guest(KernelTask *task, const uint64_t args[6], int clock_call) {
    int was_open = kernel_park_open(task);
    int64_t result = clock_call ? kernel_clock_nanosleep_guest(task, args) : kernel_nanosleep_guest(task, args[0], args[1]);
    kernel_park_close(task, was_open);
    return result;
}

// sigsuspend, pause and rt_sigtimedwait: they have done nothing when they wait (sigsuspend's mask
// is set once, kernel_signal_wait_mask_begin), so they park.
static int64_t signal_wait(KernelTask *task, int64_t (*wait)(KernelTask *, const uint64_t args[6]),
                           const uint64_t args[6]) {
    int was_open = kernel_park_open(task);
    int64_t result = wait(task, args);
    kernel_park_close(task, was_open);
    return result;
}

static int64_t sigsuspend_guest(KernelTask *task, const uint64_t args[6]) {
    return kernel_sigsuspend(task, args[0], args[1]);
}
static int64_t pause_guest(KernelTask *task, const uint64_t args[6]) {
    (void)args;
    return kernel_pause(task);
}
static int64_t sigtimedwait_guest(KernelTask *task, const uint64_t args[6]) {
    return kernel_sigtimedwait(task, args[0], args[1], args[2], args[3]);
}

// System V IPC (core/ipc/sysvipc.h): shmat maps the segment's file through the worker
// (HostMem.map_file), shmdt unmaps through its munmap.
static int64_t sysv_map(void *context, const GuestFdResource *file, const uint64_t args[6]) {
    KernelTask *task = context;
    const HostMem *mem = mem_of(task);
    return mem->map_file ? mem->map_file(task, file, args) : -LINUX_ENOSYS;
}

static int64_t sysv_unmap(void *context, uint64_t address, uint64_t size) { return munmap_guest(context, address, size); }

// msgsnd, msgrcv, semop and semtimedop may park (core/event/park.h): until they sleep they have
// changed nothing a run again would not change the same way.
static int64_t sysv(KernelTask *task, unsigned operation, const uint64_t args[5]) {
    KernelSysvMapper mapper = {.map = sysv_map, .unmap = sysv_unmap, .context = task};
    int waits = operation == KERNEL_SYSV_MSGSND || operation == KERNEL_SYSV_MSGRCV ||
                operation == KERNEL_SYSV_SEMOP || operation == KERNEL_SYSV_SEMTIMEDOP;
    int was_open = waits ? kernel_park_open(task) : 0;
    int64_t result = kernel_sysv_call(task, task->process->memory, &mapper, operation, args);
    if (waits) kernel_park_close(task, was_open);
    return result;
}

static int64_t memfd_create(KernelTask *task, const uint64_t args[6]) {
    Instance *instance = task->process->instance;
    if (instance && instance->tmpfs_rights_views && table_of(task))
        return kernel_tmpfs_memfd_create(instance, table_of(task), task->process->memory, args[0], (uint32_t)args[1]);
    const HostMem *mem = mem_of(task);
    return mem->memfd_create ? mem->memfd_create(task, args[0], args[1]) : -LINUX_ENOSYS;
}

// ioctl: the file's, but for the requests of the test-only operation (GUEST_TEST_IOCTL_*) where
// the worker enables it.
static int64_t ioctl_guest(KernelTask *task, const uint64_t args[6]) {
    uint32_t request = (uint32_t)args[1];
    if (request == GUEST_TEST_IOCTL_HOST_HANDLE || request == GUEST_TEST_IOCTL_IMPORT) {
        if (kernel_lock_files_shared(task)) return KERNEL_RESTART_EXCLUSIVE;
        GuestTestImport import = {0};
        if (request == GUEST_TEST_IOCTL_IMPORT &&
            guest_copy_in(task->process->memory, args[2], &import, sizeof(import)))
            return -LINUX_EFAULT;
        const uint64_t test[6] = {request == GUEST_TEST_IOCTL_IMPORT ? GUEST_TEST_IMPORT : GUEST_TEST_HOST_HANDLE,
                                  args[0], (uint64_t)(int64_t)import.pid, (uint64_t)import.handle};
        const HostTask *tasks = tasks_of(task);
        int64_t result = tasks->test_handle ? tasks->test_handle(task, test) : -LINUX_ENOSYS;
        if (result != -LINUX_ENOSYS) return result;
    }
    return file_call(task, KFILE_IOCTL, args);
}

// setxattr .. fremovexattr, the `index`th of the twelve calls in Linux's order (set, get, list and
// remove, each by path, by path without following a link, and by descriptor). The files of a
// process whose host keeps its own have none.
static int64_t xattr(KernelTask *task, uint64_t index, const uint64_t args[6]) {
    static const KernelFileCall operations[] = {KFILE_SETXATTR, KFILE_GETXATTR, KFILE_LISTXATTR, KFILE_REMOVEXATTR};
    if (!files_of(task)) return -LINUX_EOPNOTSUPP;
    const uint64_t normalized[6] = {args[0], args[1], args[2], args[3], args[4], index % 3};
    return file_call(task, operations[index / 3], normalized);
}

// setpgid, getpgid, getsid and setsid (`operation`), with Linux's arguments.
static int64_t job_control(KernelTask *task, enum GuestJobOperation operation, const uint64_t args[6]) {
    return kernel_job_control(task, operation, (int32_t)args[0], (int32_t)args[1]);
}

// set_tid_address: the host keeps the word, the table has the tid.
static int64_t set_tid_address(KernelTask *task, const uint64_t args[6]) {
    const HostTask *tasks = tasks_of(task);
    int64_t result = tasks->set_tid_address ? tasks->set_tid_address(task, args[0]) : -LINUX_ENOSYS;
    return result < 0 ? result : kernel_gettid(task);
}

// futex: core/'s, for the PI commands of a process whose PI futexes it keeps (core/task/sys_process.h);
// the host's operation otherwise.
static int64_t futex_guest(KernelTask *task, const uint64_t args[6]) {
    if (kernel_futex_words(task->process) && kernel_futex_is_pi(args[1])) return kernel_futex_pi_call(task, args);
    // FUTEX_WAIT and FUTEX_WAIT_BITSET have changed nothing when they wait: where core/'s table
    // keeps the word, the wait parks (core/event/futex.c, private_wait).
    const HostTask *tasks = tasks_of(task);
    if (!tasks->futex) return -LINUX_ENOSYS;
    uint32_t command = (uint32_t)args[1] & 127;
    int waits = command == KERNEL_FUTEX_WAIT || command == KERNEL_FUTEX_WAIT_BITSET;
    int was_open = waits ? kernel_park_open(task) : 0;
    int64_t result = tasks->futex(task, args);
    if (waits) kernel_park_close(task, was_open);
    return result;
}

// set_robust_list and get_robust_list (`set`): core/'s where it keeps the robust lists, ENOSYS
// otherwise.
static int64_t robust_list(KernelTask *task, int set, const uint64_t args[6]) {
    if (!kernel_futex_words(task->process)) return -LINUX_ENOSYS;
    return set ? kernel_set_robust_list(task, args[0], args[1])
               : kernel_get_robust_list(task, (int32_t)args[0], args[1], args[2]);
}

// A tid word clone writes: 4 bytes, aligned, writable.
static int tid_word(const GuestMemory *memory, uint64_t address) {
    return !(address & 3) &&
           guest_memory_prefix(memory, (GuestAddress){address}, sizeof(uint32_t), GUEST_WRITE) == sizeof(uint32_t);
}

static int64_t create_task(KernelTask *task, int kind, const uint64_t args[6], void *context) {
    (void)context;
    const HostTask *tasks = tasks_of(task);
    int64_t (*create)(KernelTask *, const uint64_t[6]) = kind == KERNEL_TASK_THREAD ? tasks->clone_thread : tasks->fork;
    return create ? create(task, args) : -LINUX_ENOSYS;
}

static int64_t clone_checked(KernelTask *task, KernelCloneArgs request, int kind);

// clone, fork and vfork (sys_task.h). The host creates the task (HostTask.clone_thread, .fork
// with KernelCloneArgs) and core/ writes the tids, the process table's (kernel_clone_task). A new thread runs no guest code before this returns in its parent, so
// it finds them written; a new process writes its own CHILD_SETTID.
int64_t kernel_clone_guest(KernelTask *task, KernelCloneArgs request, int kind) {
    const HostTask *tasks = tasks_of(task);
    // A host that cannot run a child in the parent's memory (HostTask.clone_fs_vfork) runs a
    // vfork as a copy of the process: the child does what a vfork child may do (execve, _exit)
    // in its copy, and only the parent does not wait for it.
    const uint64_t vfork = KERNEL_CLONE_VM | KERNEL_CLONE_VFORK;
    if (kind == KERNEL_TASK_PROCESS && !tasks->clone_fs_vfork && (request.flags & vfork) == vfork)
        request.flags &= ~vfork;
    // A copy of the address space: the other threads stay out of guest code meanwhile, where the
    // host needs it (HostTask.fork_quiesce).
    int quiet = kind == KERNEL_TASK_PROCESS && !(request.flags & KERNEL_CLONE_VM) && tasks->fork_quiesce &&
                tasks->fork_quiesce(task);
    int64_t result = clone_checked(task, request, kind);
    if (quiet) tasks->fork_resume(task);
    return result;
}

// kernel_clone_guest's checks and the clone, its vfork flags settled.
static int64_t clone_checked(KernelTask *task, KernelCloneArgs request, int kind) {
    const GuestMemory *memory = task->process->memory;
    uint64_t flags = request.flags;
    int error = kernel_clone_check_namespaces(task, flags);
    if (error) return error;
    if (kind == KERNEL_TASK_PROCESS) {
        error = kernel_policy_errno(kernel_policy_operation(KERNEL_POLICY_FORK));
        if (error) return error;
    }
    if ((flags & KERNEL_CLONE_PARENT_SETTID) && !tid_word(memory, request.parent_tid)) return -LINUX_EFAULT;
    if ((flags & (KERNEL_CLONE_CHILD_SETTID | KERNEL_CLONE_CHILD_CLEARTID)) && !tid_word(memory, request.child_tid))
        return -LINUX_EFAULT;
    if ((flags & KERNEL_CLONE_PIDFD) && !tid_word(memory, request.pidfd)) return -LINUX_EFAULT;
    // x86-64 CLONE_SETTLS sets FS.base. Reject an address outside the guest's
    // low canonical range before reserving a task or creating a host child.
    if ((flags & KERNEL_CLONE_SETTLS) && task->process->machine == GUEST_X86_64 &&
        request.tls >= (UINT64_C(1) << 47)) return -LINUX_EPERM;
    return kernel_clone_task(task, table_of(task), &request, kind, create_task, NULL);
}

static int64_t clone_syscall(KernelTask *task, GuestMachine machine,
                             const uint64_t args[6]) {
    KernelCloneArgs request;
    int kind = kernel_clone_decode(machine, args, &request);
    return kind < 0 ? kind : kernel_clone_guest(task, request, kind);
}

static int64_t clone3_syscall(KernelTask *task, const uint64_t args[6]) {
    KernelCloneArgs request;
    int kind = kernel_clone3_decode(task->process->memory, task->process->abi->task_size, args[0], args[1], &request);
    return kind < 0 ? kind : kernel_clone_guest(task, request, kind);
}

// The descriptor I/O calls run under KSYS_LOCK_FILE (core/syscall_table.c): each uses its open
// file through one reference taken at the start (guest_fd_use), never the descriptor number
// again, so that a close or dup2 beside it on another thread cannot change the file under it; a
// file that is not KernelFileOps.concurrent sends the call back to run with the tables alone.

// read, write and their vector forms may park (core/event/park.h) where they wait for a pipe or
// another kernel file: the park keeps the open file, and the run again works on it, whatever a
// close beside it did (kernel_call_file_use).

static int stream_error(const GuestFdResource *resource, int writing) {
    return writing && resource->ops && resource->ops->no_stream_write ? -LINUX_EINVAL : 0;
}

static int64_t transfer_scalar(KernelTask *task, GuestFileDescription *file,
                               GuestAddress address, size_t requested, int writing) {
    const GuestMemory *memory = task->process->memory;
    GuestFdResource resource = *guest_file_resource(file);
    uint32_t fixed = writing && resource.ops ? resource.ops->fixed_write_size : 0;
    if (fixed && requested != fixed) return -LINUX_EINVAL;
    size_t count = requested
        ? guest_memory_prefix(memory, address, requested, writing ? GUEST_READ : GUEST_WRITE) : 0;
    if ((requested && !count) || (fixed && count != requested)) return -LINUX_EFAULT;
    return kernel_files_transfer(files_of(task), file, memory, &(GuestIOVec){address, count}, 1, writing, 1);
}

static int64_t read_write(KernelTask *task,
                          const GuestSyscall *call, int writing) {
    if (!files_of(task)) return -LINUX_ENOSYS;
    const GuestMemory *memory = task->process->memory;
    GuestFileDescription *file;
    int64_t result = kernel_call_file_use(task, table_of(task), (int)(uint32_t)call->args[0], 0, &file);
    if (result) return result;
    result = stream_error(guest_file_resource(file), writing);
    if (!result) {
        size_t max_count = (size_t)INT32_MAX & ~(memory->page_size - 1);
        size_t requested = call->args[2] > max_count ? max_count : (size_t)call->args[2];
        int was_open = kernel_park_open(task);
        result = transfer_scalar(task, file, (GuestAddress){call->args[1]}, requested, writing);
        result = kernel_call_file_park(task, was_open, file, result);
    }
    guest_file_release(file);
    return result;
}

static int64_t pread_pwrite(KernelTask *task,
                            const uint64_t args[6], int writing) {
    return files_of(task) ? file_call(task, writing ? KFILE_PWRITE : KFILE_PREAD, args) : -LINUX_ENOSYS;
}

enum { RWF_HIPRI = 1, RWF_DSYNC = 2, RWF_SYNC = 4 };

static int64_t write_iovec_elements(KernelTask *task, GuestFileDescription *file,
                                    const GuestIOVec *vectors, size_t count, size_t maximum, uint32_t flags) {
    size_t total = 0;
    for (size_t i = 0; i < count && total < maximum; ++i) {
        size_t room = maximum - total;
        total += vectors[i].length < room ? (size_t)vectors[i].length : room;
    }
    if (!total) return 0;
    if (flags & ~(uint32_t)(RWF_HIPRI | RWF_DSYNC | RWF_SYNC)) return -LINUX_EOPNOTSUPP;

    size_t done = 0;
    for (size_t i = 0; i < count && done < total; ++i) {
        size_t room = total - done;
        size_t length = vectors[i].length < room ? (size_t)vectors[i].length : room;
        // Only the first element may park: a later one would write the earlier again.
        if (i) kernel_park_close(task, 0);
        int64_t written = transfer_scalar(task, file, vectors[i].base, length, 1);
        if (written < 0) return done ? (int64_t)done : written;
        done += (size_t)written;
        if ((size_t)written < length) break;
    }
    return (int64_t)done;
}

// readv and writev (fd, iov, iovcnt) on `file` at its own offset (`offset` -1), and preadv and
// pwritev at `offset`.
static int64_t file_vectors(KernelTask *task, GuestFileDescription *file,
                            const uint64_t args[6], int writing, int64_t offset, uint32_t flags) {
    const GuestMemory *memory = task->process->memory;
    enum { MAX_VECTORS = 1024 };
    const GuestFdResource *target = guest_file_resource(file);
    int error = offset >= 0 ? kernel_file_positioned_error(file, writing) : stream_error(target, writing);
    if (error) return error;
    if (args[2] > MAX_VECTORS) return -LINUX_EINVAL;
    // Positioned I/O checks the file's capability even when there are no vectors.
    if (!args[2] && offset < 0) return 0;
    GuestAddress address = {args[1]};
    size_t bytes = (size_t)args[2] * sizeof(GuestIOVec);
    GuestIOVec vectors[MAX_VECTORS];
    if (args[2]) { // bytes, which args[2] <= MAX_VECTORS keeps from wrapping to 0
        if (guest_memory_prefix(memory, address, bytes, GUEST_READ) != bytes) return -LINUX_EFAULT;
        guest_memory_read(memory, address.value, vectors, bytes);
    }
    // The range check applies to the imported array, even to empty vectors and
    // entries after the byte-count limit. A mapping fault is handled separately.
    for (size_t index = 0; index < args[2]; ++index) {
        if (vectors[index].length > INT64_MAX) return -LINUX_EINVAL;
        if (!guest_user_range(vectors[index].base, vectors[index].length)) return -LINUX_EFAULT;
    }
    size_t count = 0;
    size_t maximum = (size_t)INT32_MAX & ~(memory->page_size - 1);
    if (writing && offset < 0 && target->ops && target->ops->write_each_iovec)
        return write_iovec_elements(task, file, vectors, (size_t)args[2], maximum, flags);
    if (guest_memory_vectors_ready(memory, vectors, (size_t)args[2], maximum)) return -LINUX_EFAULT;
    size_t remaining = maximum;
    while (count < args[2] && remaining) {
        size_t requested = vectors[count].length > remaining ? remaining : (size_t)vectors[count].length;
        size_t valid = guest_memory_prefix(memory, vectors[count].base, requested, writing ? GUEST_READ : GUEST_WRITE);
        if (requested && !valid) {
            if (!count) return -LINUX_EFAULT;
            break;
        }
        vectors[count++].length = valid;
        remaining -= valid;
        if (valid < requested) break;
    }
    // Test RWF_* only when there is data to transfer, after the description and iovecs.
    if (remaining < maximum && (flags & ~(uint32_t)(RWF_HIPRI | RWF_DSYNC | RWF_SYNC)))
        return -LINUX_EOPNOTSUPP;
    int64_t result = offset >= 0 ? kernel_files_transfer_at(file, memory, vectors, count, writing, offset)
                                 : kernel_files_transfer(files_of(task), file, memory, vectors, count, writing, 0);
    // RWF_DSYNC and RWF_SYNC: what was written is on storage before the call returns.
    if (result > 0 && writing && (flags & (RWF_DSYNC | RWF_SYNC)) && target->ops && target->ops->fsync) {
        int synced = target->ops->fsync(target->metadata, 0);
        if (synced < 0) result = synced;
    }
    return result;
}

static int64_t io_vectors(KernelTask *task, const uint64_t args[6], int writing,
                          int64_t offset, uint32_t flags) {
    if (!files_of(task)) return -LINUX_ENOSYS;
    GuestFileDescription *file;
    int64_t result = kernel_call_file_use(task, table_of(task), (int)(uint32_t)args[0], 0, &file);
    if (result) return result;
    int was_open = kernel_park_open(task);
    result = file_vectors(task, file, args, writing, offset, flags);
    result = kernel_call_file_park(task, was_open, file, result);
    guest_file_release(file);
    return result;
}

// preadv and pwritev (fd, iov, iovcnt, offset, and the offset's high half, which a 64-bit guest
// leaves unused); with `v2`, preadv2 and pwritev2, which take RWF_* flags in args[5] and the
// offset -1 for the file's own.
static int64_t io_vectors_at(KernelTask *task, const uint64_t args[6], int writing, int v2) {
    uint32_t flags = v2 ? (uint32_t)args[5] : 0;
    int64_t offset = (int64_t)args[3];
    if (offset < -1 || (offset == -1 && !v2)) return -LINUX_EINVAL;
    return io_vectors(task, args, writing, offset, flags);
}

static int dup2_guest(GuestFdTable *files, const uint64_t args[6]) {
    int oldfd = (int)(uint32_t)args[0];
    int newfd = (int)(uint32_t)args[1];
    if (!guest_fd_get(files, oldfd) || newfd < 0 || newfd >= GUEST_FD_LIMIT) return -LINUX_EBADF;
    if (oldfd == newfd) return oldfd;
    return guest_fd_dup_exact(files, oldfd, newfd, 0);
}

// dup3: its flags, and the same descriptor twice, are EINVAL before any descriptor is looked at, as
// Linux's ksys_dup3 checks them.
static int dup3_guest(GuestFdTable *files, const uint64_t args[6]) {
    int fd = (int)(uint32_t)args[0];
    if ((args[2] & ~KOPEN_CLOEXEC) || (uint32_t)args[0] == (uint32_t)args[1]) return -LINUX_EINVAL;
    if (args[1] >= GUEST_FD_LIMIT || !guest_fd_get(files, fd)) return -LINUX_EBADF;
    unsigned flags = args[2] & KOPEN_CLOEXEC ? GUEST_FD_CLOEXEC : 0;
    return guest_fd_dup_exact(files, fd, (int)args[1], flags);
}

// close: beside the other KSYS_LOCK_PATH calls where the open file allows it (fd_table.h, "Locking").
static int64_t close_guest(KernelTask *task, int fd) {
    GuestFdTable *files = table_of(task);
    if (!kernel_lock_files_shared(task)) {
        if (guest_file_guard_flags(guest_fd_file(files, fd))) return guest_fd_close_user(files, fd, NULL);
        return guest_socket_close_fd(files, fd);
    }
    int result = guest_fd_close_concurrent(files, fd);
    return result == 1 ? KERNEL_RESTART_EXCLUSIVE : result;
}

// close_range(2), under KSYS_LOCK_FD: each open descriptor from `first` to `last` closed as close
// closes it, or, with CLOSE_RANGE_CLOEXEC, marked close-on-exec. CLOSE_RANGE_UNSHARE asks for a
// table of the caller's own first, which it has already where no other thread or CLONE_FILES child
// shares it; a shared one core cannot copy yet: ENOMEM, as Linux's when the copy cannot be made.
static int64_t close_range_guest(KernelTask *task, const uint64_t args[6]) {
    enum { CLOSE_RANGE_UNSHARE = 1u << 1, CLOSE_RANGE_CLOEXEC = 1u << 2 };
    uint32_t first = (uint32_t)args[0], last = (uint32_t)args[1];
    if ((args[2] & ~(uint64_t)(CLOSE_RANGE_UNSHARE | CLOSE_RANGE_CLOEXEC)) || first > last) return -LINUX_EINVAL;
    GuestFdTable *files = table_of(task);
    if (args[2] & CLOSE_RANGE_UNSHARE) {
        const KernelProcess *process = task->process;
        if (files->shared_owner_pid || (process->tasks && (process->tasks != task || task->next_task)))
            return -LINUX_ENOMEM;
    }
    if (first >= GUEST_FD_LIMIT) return 0;
    for (int fd = guest_fd_next(files, (int)first); fd >= 0 && (uint32_t)fd <= last; fd = guest_fd_next(files, fd + 1)) {
        int flags = guest_fd_get_flags(files, fd);
        if (flags < 0) continue; // closed meanwhile
        if (args[2] & CLOSE_RANGE_CLOEXEC) guest_fd_set_flags(files, (int)fd, (unsigned)flags | GUEST_FD_CLOEXEC);
        else guest_socket_close_fd(files, (int)fd);
    }
    return 0;
}

// fcntl runs under KSYS_LOCK_PATH: the descriptor commands and F_GETFL there, every other one
// again holding the descriptor table alone.
static int64_t fcntl_guest(KernelTask *task, GuestMachine machine, const uint64_t args[6]) {
    int fd = (int)(uint32_t)args[0];
    switch (args[1]) {
    case LINUX_F_DUPFD: case LINUX_F_DUPFD_CLOEXEC: case LINUX_F_GETFD: case LINUX_F_SETFD: case LINUX_F_GETFL:
        break;
    default:
        if (kernel_lock_files_shared(task)) return KERNEL_RESTART_EXCLUSIVE;
    }
    switch (args[1]) {
    case LINUX_F_DUPFD:
    case LINUX_F_DUPFD_CLOEXEC:
        if (!guest_fd_get(table_of(task), fd)) return -LINUX_EBADF;
        // At or above RLIMIT_NOFILE, a soft limit of 0 too, as Linux's f_dupfd.
        if (args[2] >= (uint64_t)guest_fd_soft_limit(table_of(task))) return -LINUX_EINVAL;
        return guest_fd_dup(table_of(task), fd, (int)args[2],
                            args[1] == LINUX_F_DUPFD_CLOEXEC ? GUEST_FD_CLOEXEC : 0);
    case LINUX_F_GETFD: return guest_fd_get_flags(table_of(task), fd);
    case LINUX_F_SETFD: return guest_fd_set_flags(table_of(task), fd, (unsigned)args[2]);
    case LINUX_F_GETFL: {
        if (!guest_fd_get(table_of(task), fd)) return -LINUX_EBADF;
        int64_t flags = file_call(task, KFILE_FCNTL, args);
        return flags < 0 ? flags : (int64_t)kernel_open_flags_to_arch(machine, (uint64_t)flags);
    }
    case LINUX_F_SETFL: {
        if (!guest_fd_get(table_of(task), fd)) return -LINUX_EBADF;
        uint64_t norm[6] = {
            args[0], args[1], kernel_open_flags_from_arch(machine, args[2]),
            args[3], args[4], args[5],
        };
        return file_call(task, KFILE_FCNTL, norm);
    }
    default:
        if (!guest_fd_get(table_of(task), fd)) return -LINUX_EBADF;
        return file_call(task, KFILE_FCNTL, args);
    }
}

static int64_t get_limit(const GuestMemory *memory, uint32_t resource, uint64_t address) {
    uint64_t limits[2];
    switch (resource) {
    case 3: // RLIMIT_STACK
        limits[0] = memory->start_stack_size ? memory->start_stack_size : memory->stack.size;
        limits[1] = UINT64_MAX;
        break;
    case 7: // RLIMIT_NOFILE
        limits[0] = GUEST_FD_DEFAULT_SOFT;
        limits[1] = GUEST_FD_DEFAULT_HARD;
        break;
    case 0: case 1: case 2: case 4: case 5: case 6: case 8: case 9:
    case 10: case 11: case 12: case 13: case 14: case 15:
        limits[0] = limits[1] = UINT64_MAX;
        break;
    default: return -LINUX_EINVAL;
    }
    if (guest_memory_prefix(memory, (GuestAddress){address}, sizeof(limits), GUEST_WRITE) != sizeof(limits))
        return -LINUX_EFAULT;
    guest_memory_write(memory, address, limits, sizeof(limits));
    return 0;
}

enum { LINUX_RLIMIT_CORE = 4, LINUX_RLIMIT_NOFILE = 7 };

// RLIMIT_CORE, which the process table keeps (KernelPidRecord.core_limit): the old limits into
// `old_address` and the new ones from `new_address`, each unless 0. -ENOSYS without a table.
static int64_t core_limit(KernelTask *task, uint64_t new_address, uint64_t old_address) {
    KernelProcessTable *table = kernel_process_table(task->process);
    if (!table) return -LINUX_ENOSYS;
    const GuestMemory *memory = task->process->memory;
    uint64_t limit[2], old[2];
    if (new_address) {
        if (guest_memory_prefix(memory, (GuestAddress){new_address}, sizeof(limit), GUEST_READ) != sizeof(limit))
            return -LINUX_EFAULT;
        guest_memory_read(memory, new_address, limit, sizeof(limit));
    }
    if (old_address &&
        guest_memory_prefix(memory, (GuestAddress){old_address}, sizeof(old), GUEST_WRITE) != sizeof(old))
        return -LINUX_EFAULT;
    int may_raise = kernel_cred_capable(kernel_task_cred(task), KERNEL_CAP_SYS_RESOURCE);
    int error = kernel_ptable_core_limit(table, task->process->pid, new_address ? limit : NULL, old, may_raise);
    if (error) return error;
    if (old_address) guest_memory_write(memory, old_address, old, sizeof(old));
    return 0;
}

static int64_t prlimit_guest(KernelTask *task, const uint64_t args[6]) {
    const GuestMemory *memory = task->process->memory;
    int32_t pid = (int32_t)args[0];
    uint32_t resource = (uint32_t)args[1];
    KernelProcessTable *table = kernel_process_table(task->process);
    if (table) {
        uint64_t new_lim[2] = {0, 0}, old_lim[2] = {0, 0};
        if (args[2]) {
            if (guest_memory_prefix(memory, (GuestAddress){args[2]}, sizeof(new_lim), GUEST_READ) != sizeof(new_lim))
                return -LINUX_EFAULT;
            guest_memory_read(memory, args[2], new_lim, sizeof(new_lim));
        }
        if (args[3] &&
            guest_memory_prefix(memory, (GuestAddress){args[3]}, sizeof(old_lim), GUEST_WRITE) != sizeof(old_lim))
            return -LINUX_EFAULT;
        uint64_t def_stack = memory->start_stack_size ? memory->start_stack_size : memory->stack.size;
        // Any thread names its process, as Linux's find_task_by_vpid finds it, the caller's own too.
        if (pid > 0) {
            int32_t group = kernel_ptable_thread_group(table, pid);
            if (group < 0) return group;
            pid = group;
        }
        int self = !pid || pid == task->process->pid;
        GuestFdTable *fds = self ? table_of(task) : NULL;
        // RLIMIT_NOFILE of a process that never set it: the instance's (kernel_ptable_nofile).
        uint64_t nofile[2];
        kernel_ptable_nofile(table, nofile);
        // No RLIMIT_NOFILE above fs.nr_open, which is what a table holds (Linux's do_prlimit).
        if (args[2] && resource == LINUX_RLIMIT_NOFILE && new_lim[1] > (uint64_t)GUEST_FD_LIMIT &&
            new_lim[0] <= new_lim[1])
            return -LINUX_EPERM;
        int error = kernel_ptable_rlimit(table, task->process->pid, kernel_task_cred(task), pid, resource,
                                         args[2] ? new_lim : NULL, args[3] ? old_lim : NULL, def_stack, nofile[0],
                                         nofile[1]);
        if (error) return error;
        if (args[2] && self && resource == LINUX_RLIMIT_NOFILE && fds) {
            int soft = new_lim[0] > (uint64_t)GUEST_FD_LIMIT ? GUEST_FD_LIMIT : (int)new_lim[0];
            guest_fd_set_limit(fds, soft);
        } else if (args[2] && resource == LINUX_RLIMIT_NOFILE) {
            // Another process's descriptors may be in another worker: each of its threads looks at
            // its record again before its next call (kernel_observe_refresh), as Linux's next
            // allocation reads the new limit. Through the word in its record, which every host
            // process of the instance maps, on every host, the WebAssembly worker's too.
            kernel_ptable_observe(table, pid);
        }
        if (args[3]) guest_memory_write(memory, args[3], old_lim, sizeof(old_lim));
        return 0;
    }
    if (pid && pid != kernel_getpid(task)) return -LINUX_EPERM;
    if (args[3]) {
        int64_t err = get_limit(memory, resource, args[3]);
        if (err < 0) return err;
    }
    if (args[2]) {
        uint64_t new_lim[2];
        if (guest_memory_prefix(memory, (GuestAddress){args[2]}, sizeof(new_lim), GUEST_READ) != sizeof(new_lim))
            return -LINUX_EFAULT;
        guest_memory_read(memory, args[2], new_lim, sizeof(new_lim));
        if (new_lim[0] > new_lim[1]) return -LINUX_EINVAL;
    }
    return 0;
}

static int64_t getpriority_guest(KernelTask *task, const uint64_t args[6]) {
    KernelProcessTable *table = kernel_process_table(task->process);
    if (!table) return 20;
    return kernel_ptable_getpriority(table, task->tid, (int)(int32_t)args[0], (int32_t)args[1]);
}

static int64_t setpriority_guest(KernelTask *task, const uint64_t args[6]) {
    KernelProcessTable *table = kernel_process_table(task->process);
    if (!table) return 0;
    return kernel_ptable_setpriority(table, task->tid, kernel_task_cred(task), (int)(int32_t)args[0],
                                     (int32_t)args[1], (int)(int32_t)args[2]);
}

// syslog(2) on the instance's log (core/fs/kmsg.h). READ waits for a record, as Linux's.
typedef struct {
    Instance *instance;
    char *buffer;
    size_t length;
} SyslogRead;

static int64_t syslog_read_attempt(void *context) {
    SyslogRead *read = context;
    return kernel_kmsg_syslog(read->instance, KERNEL_SYSLOG_READ, read->buffer, read->length, 0);
}

static int64_t syslog_guest(KernelTask *task, const uint64_t args[6]) {
    Instance *instance = task->process->instance;
    if (!instance || !instance->kmsg) return -LINUX_ENOSYS;
    int action = (int)(int32_t)args[0];
    int32_t length = (int32_t)args[2];
    const KernelCredentials *cred = kernel_task_cred(task);
    int privileged = kernel_cred_capable(cred, KERNEL_CAP_SYSLOG) || kernel_cred_capable(cred, KERNEL_CAP_SYS_ADMIN);
    int error = kernel_kmsg_syslog_allowed(instance, action, privileged, 0);
    if (error) return error;
    if (action != KERNEL_SYSLOG_READ && action != KERNEL_SYSLOG_READ_ALL && action != KERNEL_SYSLOG_READ_CLEAR)
        return kernel_kmsg_syslog(instance, action, NULL, length < 0 ? 0 : (size_t)length, 0);
    if (!args[1] || length < 0) return -LINUX_EINVAL;
    if (!length) return 0;
    const GuestMemory *memory = task->process->memory;
    // No formatting of the log is longer: a record of n bytes is at most n + 1 lines, each with a
    // prefix shorter than the record's header in the ring.
    size_t room = (size_t)length < 32u * KERNEL_KMSG_BYTES ? (size_t)length : 32u * KERNEL_KMSG_BYTES;
    SyslogRead read = {instance, malloc(room), room};
    if (!read.buffer) return -LINUX_ENOMEM;
    int64_t result = action == KERNEL_SYSLOG_READ
                         ? kernel_wake_wait(instance->wake, kernel_kmsg_point(instance), syslog_read_attempt, &read)
                         : kernel_kmsg_syslog(instance, action, read.buffer, room, 0);
    // What was read is gone even when it cannot be copied, as Linux's copy_to_user after the read.
    if (result > 0 && guest_memory_prefix(memory, (GuestAddress){args[1]}, (size_t)result, GUEST_WRITE) != (size_t)result)
        result = -LINUX_EFAULT;
    if (result > 0) guest_memory_write(memory, args[1], read.buffer, (size_t)result);
    free(read.buffer);
    return result;
}

static GuestSyscallResult reboot_guest(KernelTask *task, const uint64_t args[6]) {
    int64_t result = kernel_reboot(task, args);
    if (result == KERNEL_REBOOT_EXIT) return (GuestSyscallResult){.value = 0, .exited = GUEST_EXIT_THREAD};
    return (GuestSyscallResult){.value = result};
}

static int64_t epoll_control(KernelTask *task,
                             const uint64_t args[6], size_t data_offset) {
    const GuestMemory *memory = task->process->memory;
    if (!events_of(task) || !events_of(task)->control) return -LINUX_ENOSYS;
    int operation = (int)(uint32_t)args[1];
    GuestFdEvent event = {0};
    if (operation != GUEST_EVENT_DEL) {
        size_t size = data_offset + sizeof(event.data);
        if (guest_memory_prefix(memory, (GuestAddress){args[3]}, size, GUEST_READ) != size)
            return -LINUX_EFAULT;
        guest_memory_read(memory, args[3], &event.flags, sizeof(event.flags));
        guest_memory_read(memory, args[3] + data_offset, &event.data, sizeof(event.data));
    }
    return events_of(task)->control(table_of(task), (int)(uint32_t)args[0], operation, (int)(uint32_t)args[2], event);
}

typedef enum { WAIT_TIMESPEC = 1, WAIT_TIMEVAL = 1000 } WaitTimeoutFormat;

static int read_relative_timeout(const GuestMemory *memory, uint64_t address, WaitTimeoutFormat format,
                                 int64_t *out) {
    int64_t value[2];
    *out = -1;
    if (!address) return 0;
    if (guest_copy_in(memory, address, value, sizeof(value))) return -LINUX_EFAULT;
    if (format == WAIT_TIMEVAL) {
        // select carries whole microseconds into seconds before validating the pair.
        value[0] = (int64_t)((uint64_t)value[0] + (uint64_t)(value[1] / 1000000));
        value[1] = (value[1] % 1000000) * WAIT_TIMEVAL;
    }
    if (value[0] < 0 || value[1] < 0 || value[1] >= 1000000000) return -LINUX_EINVAL;
    *out = value[0] > (INT64_MAX - value[1]) / 1000000000 ? INT64_MAX : value[0] * 1000000000 + value[1];
    return 0;
}

// The raw ppoll, select and pselect6 syscalls can return the time left to the caller.
static void write_relative_timeout(const GuestMemory *memory, uint64_t address, WaitTimeoutFormat format,
                                   int64_t remaining) {
    if (!address || remaining < 0) return;
    int64_t value[2] = {remaining / 1000000000, remaining % 1000000000 / format};
    if (guest_memory_prefix(memory, (GuestAddress){address}, sizeof(value), GUEST_WRITE) == sizeof(value))
        guest_memory_write(memory, address, value, sizeof(value));
}

typedef enum { EPOLL_WAIT, EPOLL_PWAIT, EPOLL_PWAIT2 } EpollWaitKind;

// The most events one epoll_wait gathers (epoll_wait_guest).
enum { EPOLL_WAIT_BATCH = 4096 };

static int64_t epoll_wait_guest(KernelTask *task, const uint64_t args[6],
                                size_t data_offset, EpollWaitKind kind) {
    const GuestMemory *memory = task->process->memory;
    if (!events_of(task) || !events_of(task)->wait) return -LINUX_ENOSYS;
    int64_t deadline_ns = -1;
    if (kind == EPOLL_PWAIT2) {
        int error = read_relative_timeout(memory, args[3], WAIT_TIMESPEC, &deadline_ns);
        if (error) return error;
    } else if ((int32_t)args[3] >= 0) {
        deadline_ns = (int64_t)(int32_t)args[3] * 1000000;
    }
    // Fixed when the call first runs, not again when it runs after a park (core/event/park.h).
    if (deadline_ns > 0) deadline_ns = kernel_park_timeout(task, deadline_ns);
    int set_mask = kind != EPOLL_WAIT && args[4];
    uint64_t mask = 0;
    if (set_mask) {
        if (args[5] != sizeof(mask)) return -LINUX_EINVAL;
        if (guest_memory_prefix(memory, (GuestAddress){args[4]}, sizeof(mask), GUEST_READ) != sizeof(mask))
            return -LINUX_EFAULT;
        guest_memory_read(memory, args[4], &mask, sizeof(mask));
    }
    size_t size = data_offset + sizeof(uint64_t);
    int limit = (int)(uint32_t)args[2];
    if (limit <= 0 || (size_t)limit > INT32_MAX / size) return -LINUX_EINVAL;
    // At most so many at a time (Linux's own bound is INT_MAX / sizeof(struct epoll_event)): fewer
    // than asked is what any wait may return.
    if (limit > EPOLL_WAIT_BATCH) limit = EPOLL_WAIT_BATCH;
    GuestAddress address = {args[1]};
    if (guest_memory_prefix(memory, address, size, GUEST_WRITE) != size) return -LINUX_EFAULT;
    GuestFdEvent stack_events[64];
    GuestFdEvent *events = (size_t)limit <= 64 ? stack_events : kernel_call_alloc((size_t)limit * sizeof(*events));
    if (!events) return -LINUX_ENOMEM;
    if (set_mask) kernel_signal_wait_mask_begin(task, mask);
    int was_open = kernel_park_open(task);
    int64_t count = events_of(task)->wait(table_of(task), (int)(uint32_t)args[0], events, (size_t)limit, deadline_ns);
    kernel_park_close(task, was_open);
    if (set_mask) kernel_signal_wait_mask_end(task, count);
    if (count <= 0) {
        if (events != stack_events) kernel_call_free(events);
        return count;
    }
    // The host wait can release the FD and memory locks. Check the output again.
    if (guest_memory_prefix(memory, address, (size_t)count * size, GUEST_WRITE) != (size_t)count * size) {
        if (events != stack_events) kernel_call_free(events);
        return -LINUX_EFAULT;
    }
    for (int64_t index = 0; index < count; ++index) {
        unsigned char output[sizeof(GuestFdEvent)] = {0};
        memcpy(output, &events[index].flags, sizeof(events[index].flags));
        memcpy(output + data_offset, &events[index].data, sizeof(events[index].data));
        GuestAddress dst = {address.value + (size_t)index * size};
        if (guest_copy_out_prefix(memory, dst, output, size) != size) {
            count = -LINUX_EFAULT;
            break;
        }
    }
    if (events != stack_events) kernel_call_free(events);
    return count;
}

static int64_t poll_guest(KernelTask *task,
                          const uint64_t args[6], int precise) {
    const GuestMemory *memory = task->process->memory;
    int64_t remaining = -1;
    uint64_t timeout_address = precise ? args[2] : 0;
    int set_mask = precise && args[3];
    uint64_t sigmask = 0;
    if (precise) {
        int error = read_relative_timeout(memory, timeout_address, WAIT_TIMESPEC, &remaining);
        if (error) return error;
        if (set_mask) {
            if (args[4] != sizeof(sigmask)) return -LINUX_EINVAL;
            if (guest_copy_in(memory, args[3], &sigmask, sizeof(sigmask))) return -LINUX_EFAULT;
        }
    } else if ((int32_t)args[2] >= 0) {
        remaining = (int64_t)(int32_t)args[2] * 1000000;
    }
    if (!events_of(task) || !events_of(task)->poll)
        return -LINUX_ENOSYS;

    _Static_assert(sizeof(GuestPollFd) == 8, "Linux pollfd layout");
    uint32_t count = (uint32_t)args[1];
    // More than RLIMIT_NOFILE entries are EINVAL, as Linux's do_sys_poll.
    if (count > (uint32_t)guest_fd_soft_limit(table_of(task))) return -LINUX_EINVAL;
    GuestAddress address = {args[0]};
    size_t bytes = count * sizeof(GuestPollFd);
    GuestPollFd stack_fds[64];
    GuestPollFd *fds = count <= 64 ? stack_fds : kernel_call_alloc(bytes);
    if (!fds) return -LINUX_ENOMEM;
    if (bytes) {
        if (guest_memory_prefix(memory, address, bytes, GUEST_READ) != bytes) {
            if (fds != stack_fds) kernel_call_free(fds);
            return -LINUX_EFAULT;
        }
        guest_memory_read(memory, address.value, fds, bytes);
    }
    int update_timeout = timeout_address && remaining > 0;
    if (set_mask) kernel_signal_wait_mask_begin(task, sigmask);
    int was_open = kernel_park_open(task);
    int64_t result = events_of(task)->poll(table_of(task), fds, count, &remaining);
    kernel_park_close(task, was_open);
    if (set_mask) kernel_signal_wait_mask_end(task, result);
    if (result == KERNEL_PARK) update_timeout = 0;
    if (result >= 0 && bytes) {
        // Only revents needs write access. Earlier entries stay written if a later store faults.
        size_t prefix = guest_memory_prefix(memory, address, bytes, GUEST_WRITE) / sizeof(GuestPollFd);
        for (size_t i = 0; i < prefix; ++i)
            guest_memory_write(memory, address.value + i * sizeof(GuestPollFd) + offsetof(GuestPollFd, revents),
                               &fds[i].revents, sizeof(fds[i].revents));
        for (size_t i = prefix; i < count; ++i) {
            uint64_t field = address.value + i * sizeof(GuestPollFd) + offsetof(GuestPollFd, revents);
            int error = guest_copy_out(memory, field, &fds[i].revents, sizeof(fds[i].revents));
            if (error) {
                result = error;
                break;
            }
        }
    }
    if (fds != stack_fds) kernel_call_free(fds);
    if (update_timeout) write_relative_timeout(memory, timeout_address, WAIT_TIMESPEC, remaining);
    return result;
}

// select and pselect6 through the host's poll: `nfds` and the three fd sets at args[0..3], with
// *remaining_ns the time to wait (-1 for no limit), updated, and `mask` the signal mask to wait
// with (NULL for the thread's own). Returns the number of bits set or a negative errno.
static int64_t select_fds(KernelTask *task, const uint64_t args[6], int64_t *remaining_ns,
                          const uint64_t *mask) {
    const GuestMemory *memory = task->process->memory;
    if (!events_of(task) || !events_of(task)->poll) return -LINUX_ENOSYS;
    int32_t nfds = (int32_t)args[0];
    if (nfds < 0) return -LINUX_EINVAL;
    // No descriptor lies above the table's end (Linux's fdt->max_fds, to which it cuts nfds).
    int32_t end = guest_fd_table_end(table_of(task));
    if (nfds > end) nfds = end;

    // The native 64-bit ABI copies whole fd-set words even if nfds ends inside one. The three sets
    // in, then the three out.
    size_t words = ((size_t)nfds + 63) / 64, set_bytes = words * sizeof(uint64_t);
    uint64_t stack_sets[6 * 64];
    uint64_t *sets = words <= 64 ? stack_sets : kernel_call_alloc(6 * set_bytes);
    if (!sets) return -LINUX_ENOMEM;
    memset(sets, 0, 6 * set_bytes);
    uint64_t *in_sets[3] = {sets, sets + words, sets + 2 * words};
    uint64_t *out_sets[3] = {sets + 3 * words, sets + 4 * words, sets + 5 * words};
    for (int s = 0; s < 3; ++s) {
        if (!args[1 + s] || !set_bytes) continue;
        int error = guest_copy_in(memory, args[1 + s], in_sets[s], set_bytes);
        if (error) {
            if (sets != stack_sets) kernel_call_free(sets);
            return error;
        }
    }

    GuestPollFd stack_fds[64];
    GuestPollFd *fds = nfds <= 64 ? stack_fds : kernel_call_alloc((size_t)nfds * sizeof(*fds));
    if (!fds) {
        if (sets != stack_sets) kernel_call_free(sets);
        return -LINUX_ENOMEM;
    }
    uint32_t count = 0;
    for (int32_t fd = 0; fd < nfds; ++fd) {
        uint64_t bit = UINT64_C(1) << (fd % 64);
        size_t word = (size_t)fd / 64;
        int16_t ev = 0;
        if (in_sets[0][word] & bit) ev |= GUEST_EVENT_IN;
        if (in_sets[1][word] & bit) ev |= GUEST_EVENT_OUT;
        if (in_sets[2][word] & bit) ev |= GUEST_EVENT_PRI;
        if (ev) fds[count++] = (GuestPollFd){.fd = fd, .events = ev, .revents = 0};
    }

    if (mask) kernel_signal_wait_mask_begin(task, *mask);
    int was_open = kernel_park_open(task);
    int64_t result = events_of(task)->poll(table_of(task), fds, count, remaining_ns);
    kernel_park_close(task, was_open);
    if (mask) kernel_signal_wait_mask_end(task, result);
    if (result < 0) {
        if (fds != stack_fds) kernel_call_free(fds);
        if (sets != stack_sets) kernel_call_free(sets);
        return result;
    }

    int64_t ready_bits = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (fds[i].revents & 0x020) {
            if (fds != stack_fds) kernel_call_free(fds);
            if (sets != stack_sets) kernel_call_free(sets);
            return -LINUX_EBADF; // POLLNVAL
        }
        int32_t fd = fds[i].fd;
        uint64_t bit = UINT64_C(1) << (fd % 64);
        size_t word = (size_t)fd / 64;
        if ((fds[i].events & GUEST_EVENT_IN) && (fds[i].revents & (GUEST_EVENT_IN | GUEST_EVENT_HUP | GUEST_EVENT_ERR))) {
            out_sets[0][word] |= bit;
            ++ready_bits;
        }
        if ((fds[i].events & GUEST_EVENT_OUT) && (fds[i].revents & (GUEST_EVENT_OUT | GUEST_EVENT_ERR))) {
            out_sets[1][word] |= bit;
            ++ready_bits;
        }
        if ((fds[i].events & GUEST_EVENT_PRI) && (fds[i].revents & GUEST_EVENT_PRI)) {
            out_sets[2][word] |= bit;
            ++ready_bits;
        }
    }
    if (fds != stack_fds) kernel_call_free(fds);
    int error = 0;
    for (int s = 0; s < 3 && !error; ++s)
        if (args[1 + s] && set_bytes) error = guest_copy_out(memory, args[1 + s], out_sets[s], set_bytes);
    if (sets != stack_sets) kernel_call_free(sets);
    return error ? error : ready_bits;
}

static int64_t select_guest(KernelTask *task, const uint64_t args[6]) {
    const GuestMemory *memory = task->process->memory;
    int64_t remaining;
    int error = read_relative_timeout(memory, args[4], WAIT_TIMEVAL, &remaining);
    if (error) return error;
    int update_timeout = remaining > 0;
    int64_t result = select_fds(task, args, &remaining, NULL);
    if (update_timeout && result != KERNEL_PARK) write_relative_timeout(memory, args[4], WAIT_TIMEVAL, remaining);
    return result;
}

static int64_t pselect_guest(KernelTask *task, const uint64_t args[6]) {
    const GuestMemory *memory = task->process->memory;
    int64_t remaining;
    int error = read_relative_timeout(memory, args[4], WAIT_TIMESPEC, &remaining);
    if (error) return error;
    int update_timeout = remaining > 0;
    uint64_t mask = 0;
    int set_mask = 0;
    if (args[5]) {
        uint64_t sigarg[2];
        if (guest_copy_in(memory, args[5], sigarg, sizeof(sigarg))) return -LINUX_EFAULT;
        if (sigarg[0]) {
            if (sigarg[1] != sizeof(mask)) return -LINUX_EINVAL;
            if (guest_copy_in(memory, sigarg[0], &mask, sizeof(mask))) return -LINUX_EFAULT;
            set_mask = 1;
        }
    }
    int64_t result = select_fds(task, args, &remaining, set_mask ? &mask : NULL);
    if (update_timeout && result != KERNEL_PARK) write_relative_timeout(memory, args[4], WAIT_TIMESPEC, remaining);
    return result;
}

static GuestSyscallResult dispatch_aarch64(KernelTask *task,
                                           const GuestSyscall *call) {
    const GuestMemory *memory = task->process->memory;
    const uint64_t *args = call->args;
    switch (call->number) {
    case 5: case 6: case 7: case 8: case 9: case 10: case 11: case 12: case 13: case 14: case 15: case 16:
        return (GuestSyscallResult){.value = xattr(task, call->number - 5, args)};
    case 39: return (GuestSyscallResult){.value = file_call(task, KFILE_UMOUNT, args)};
    case 40: return (GuestSyscallResult){.value = file_call(task, KFILE_MOUNT, args)};
    case 17: return (GuestSyscallResult){.value = file_call(task, KFILE_GETCWD, args)};
    case 19: return (GuestSyscallResult){.value = events_of(task) && events_of(task)->counter
        ? events_of(task)->counter(table_of(task), (uint32_t)args[0], (uint32_t)args[1]) : -LINUX_ENOSYS};
    case 20: return (GuestSyscallResult){.value = events_of(task) && events_of(task)->create
        ? events_of(task)->create(table_of(task), (uint32_t)args[0]) : -LINUX_ENOSYS};
    case 21: return (GuestSyscallResult){.value = epoll_control(task, args, 8)};
    case 22: return (GuestSyscallResult){.value = epoll_wait_guest(task, args, 8, EPOLL_PWAIT)};
    case 23: return (GuestSyscallResult){.value = guest_fd_dup(table_of(task), (int)(uint32_t)args[0], 0, 0)};
    case 24: return (GuestSyscallResult){.value = dup3_guest(table_of(task), args)};
    case 25: return (GuestSyscallResult){.value = fcntl_guest(task, GUEST_AARCH64, args)};
    case 26: return (GuestSyscallResult){.value = inotify_init_guest(task, (uint32_t)args[0])};
    case 27: return (GuestSyscallResult){.value = inotify_add_watch_guest(task, (int)(uint32_t)args[0])};
    case 28: return (GuestSyscallResult){.value = inotify_rm_watch_guest(task, (int)(uint32_t)args[0])};
    case 29: return (GuestSyscallResult){.value = ioctl_guest(task, args)};
    case 32: return (GuestSyscallResult){.value = file_call(task, KFILE_FLOCK, args)};
    case 33: return (GuestSyscallResult){.value = file_call(task, KFILE_MKNODAT, args)};
    case 34: return (GuestSyscallResult){.value = file_call(task, KFILE_MKDIRAT, args)};
    case 35: return (GuestSyscallResult){.value = file_call(task, KFILE_UNLINKAT, args)};
    case 36: return (GuestSyscallResult){.value = file_call(task, KFILE_SYMLINKAT, args)};
    case 37: return (GuestSyscallResult){.value = file_call(task, KFILE_LINKAT, args)};
    case 38: return (GuestSyscallResult){.value = file_call(task, KFILE_RENAMEAT,
        (const uint64_t[6]){args[0], args[1], args[2], args[3]})};
    case 43: return (GuestSyscallResult){.value = file_call(task, KFILE_STATFS, args)};
    case 44: return (GuestSyscallResult){.value = file_call(task, KFILE_FSTATFS, args)};
    case 45: return (GuestSyscallResult){.value = file_call(task, KFILE_TRUNCATE, args)};
    case 46: return (GuestSyscallResult){.value = file_call(task, KFILE_FTRUNCATE, args)};
    case 47: return (GuestSyscallResult){.value = file_call(task, KFILE_FALLOCATE, args)};
    case 48: return (GuestSyscallResult){.value = file_call(task, KFILE_ACCESSAT,
        (const uint64_t[6]){args[0], args[1], args[2]})};
    case 49: return (GuestSyscallResult){.value = file_call(task, KFILE_CHDIR, args)};
    case 50: return (GuestSyscallResult){.value = file_call(task, KFILE_FCHDIR, args)};
    case 51: return (GuestSyscallResult){.value = kernel_files_chroot(files_of(task), memory, args[0])};
    case 52: return (GuestSyscallResult){.value = file_call(task, KFILE_FCHMOD, args)};
    case 53: return (GuestSyscallResult){.value = file_call(task, KFILE_FCHMODAT,
        (const uint64_t[6]){args[0], args[1], args[2]})};
    case 54: return (GuestSyscallResult){.value = file_call(task, KFILE_FCHOWNAT, args)};
    case 55: return (GuestSyscallResult){.value = file_call(task, KFILE_FCHOWN, args)};
    case 56: return (GuestSyscallResult){.value = file_call(task, KFILE_OPENAT,
        (const uint64_t[6]){args[0], args[1], kernel_open_flags_from_aarch64(args[2]), args[3]})};
    case 57: return (GuestSyscallResult){.value = close_guest(task, (int)(uint32_t)args[0])};
    case 59: return (GuestSyscallResult){.value = pipe_call(task, args[0], args[1])};
    case 61: return (GuestSyscallResult){.value = file_call(task, KFILE_GETDENTS,
        (const uint64_t[6]){args[0], args[1], args[2]})};
    case 62: return (GuestSyscallResult){.value = file_call(task, KFILE_LSEEK, args)};
    case 63: return (GuestSyscallResult){.value = read_write(task, call, 0)};
    case 64: return (GuestSyscallResult){.value = read_write(task, call, 1)};
    case 65: return (GuestSyscallResult){.value = io_vectors(task, args, 0, -1, 0)};
    case 66: return (GuestSyscallResult){.value = io_vectors(task, args, 1, -1, 0)};
    case 67: return (GuestSyscallResult){.value = pread_pwrite(task, args, 0)};
    case 68: return (GuestSyscallResult){.value = pread_pwrite(task, args, 1)};
    case 69: return (GuestSyscallResult){.value = io_vectors_at(task, args, 0, 0)};
    case 70: return (GuestSyscallResult){.value = io_vectors_at(task, args, 1, 0)};
    case 72: return (GuestSyscallResult){.value = pselect_guest(task, args)};
    case 73: return (GuestSyscallResult){.value = poll_guest(task, args, 1)};
    case 74: return (GuestSyscallResult){.value = signalfd_guest(task, args, 1)};
    case 78: return (GuestSyscallResult){.value = file_call(task, KFILE_READLINKAT, args)};
    case 79: return (GuestSyscallResult){.value = file_call(task, KFILE_STATAT, args)};
    case 80: return (GuestSyscallResult){.value = file_call(task, KFILE_FSTAT, args)};
    case 82: case 83: return (GuestSyscallResult){.value = file_call(task, KFILE_FSYNC, args)};
    case 85: return (GuestSyscallResult){.value = timerfd_call(task, 0, args)};
    case 86: return (GuestSyscallResult){.value = timerfd_call(task, 1, args)};
    case 87: return (GuestSyscallResult){.value = timerfd_call(task, 2, args)};
    case 88: return (GuestSyscallResult){.value = file_call(task, KFILE_UTIMENSAT,
        (const uint64_t[6]){args[0], args[1], args[2], args[3], KERNEL_TIMES_TIMESPEC})};
    case 90: return (GuestSyscallResult){.value = kernel_sys_capget(task, args[0], args[1])};
    case 91: return (GuestSyscallResult){.value = kernel_sys_capset(task, args[0], args[1])};
    case 93: return (GuestSyscallResult){.value = args[0] & 255, .exited = GUEST_EXIT_THREAD};
    case 94: return (GuestSyscallResult){.value = args[0] & 255, .exited = GUEST_EXIT_PROCESS};
    case 95: return (GuestSyscallResult){.value = kernel_waitid(task, table_of(task), args)};
    case 96: return (GuestSyscallResult){.value = set_tid_address(task, args)};
    case 97: return (GuestSyscallResult){.value = kernel_sys_unshare(task, args[0])};
    case 98: return (GuestSyscallResult){.value = futex_guest(task, args)};
    case 99: return (GuestSyscallResult){.value = robust_list(task, 1, args)};
    case 100: return (GuestSyscallResult){.value = robust_list(task, 0, args)};
    case 101: return (GuestSyscallResult){.value = sleep_guest(task, args, 0)};
    case 117: return (GuestSyscallResult){.value = kernel_sys_ptrace(task, args)};
    case 270: return (GuestSyscallResult){.value = kernel_sys_process_vm(task, args, 0)};
    case 271: return (GuestSyscallResult){.value = kernel_sys_process_vm(task, args, 1)};
    case 102: return (GuestSyscallResult){.value = kernel_sys_getitimer(task, args[0], args[1])};
    case 103: return (GuestSyscallResult){.value = kernel_sys_setitimer(task, args[0], args[1], args[2])};
    case 107: return (GuestSyscallResult){.value = kernel_sys_timer_create(task, args[0], args[1], args[2])};
    case 108: return (GuestSyscallResult){.value = kernel_sys_timer_gettime(task, args[0], args[1])};
    case 109: return (GuestSyscallResult){.value = kernel_sys_timer_getoverrun(task, args[0])};
    case 110: return (GuestSyscallResult){.value = kernel_sys_timer_settime(task, args[0], args[1], args[2], args[3])};
    case 111: return (GuestSyscallResult){.value = kernel_sys_timer_delete(task, args[0])};
    case 116: return (GuestSyscallResult){.value = syslog_guest(task, args)};
    case 142: return reboot_guest(task, args);
    case 112: return (GuestSyscallResult){.value = kernel_clock_settime_guest(task, args)};
    case 113: return (GuestSyscallResult){.value = kernel_clock_call(task, KERNEL_CLOCK_GETTIME, args)};
    case 114: return (GuestSyscallResult){.value = kernel_clock_call(task, KERNEL_CLOCK_GETRES, args)};
    case 115: return (GuestSyscallResult){.value = sleep_guest(task, args, 1)};
    case 118: return (GuestSyscallResult){.value = kernel_sched_setscheduler(task, (int32_t)args[0], 0, args[1], 1)};
    case 119: return (GuestSyscallResult){.value = kernel_sched_setscheduler(task, (int32_t)args[0], (int32_t)args[1], args[2], 0)};
    case 120: return (GuestSyscallResult){.value = kernel_sched_getscheduler(task, (int32_t)args[0])};
    case 121: return (GuestSyscallResult){.value = kernel_sched_getparam(task, (int32_t)args[0], args[1])};
    case 122: return (GuestSyscallResult){.value = kernel_sched_setaffinity(task, args)};
    case 123: return (GuestSyscallResult){.value = kernel_sched_getaffinity(task, args)};
    case 274: return (GuestSyscallResult){.value = kernel_sched_setattr(task, args)};
    case 275: return (GuestSyscallResult){.value = kernel_sched_getattr(task, args)};
    case 30: return (GuestSyscallResult){.value = kernel_ioprio_set(task, args)};
    case 31: return (GuestSyscallResult){.value = kernel_ioprio_get(task, args)};
    case 124: return (GuestSyscallResult){.value = sched_yield_guest(task)};
    case 125: return (GuestSyscallResult){.value = (args[0] == 1 || args[0] == 2) ? 99 : 0}; // sched_get_priority_max
    case 126: return (GuestSyscallResult){.value = (args[0] == 1 || args[0] == 2) ? 1 : 0};  // sched_get_priority_min
    case 129: return (GuestSyscallResult){.value = kernel_kill(task, args[0], args[1])};
    case 130: return (GuestSyscallResult){.value = kernel_tkill(task, args[0], args[1])};
    case 131: return (GuestSyscallResult){.value = kernel_tgkill(task, args[0], args[1], args[2])};
    case 132: return (GuestSyscallResult){.value = kernel_sigaltstack(task, args[0], args[1])};
    case 133: return (GuestSyscallResult){.value = signal_wait(task, sigsuspend_guest, args)};
    case 134: return (GuestSyscallResult){.value = kernel_sigaction(task, args[0], args[1], args[2], args[3])};
    case 135: return (GuestSyscallResult){.value = kernel_sigprocmask(task, args[0], args[1], args[2], args[3])};
    case 136: return (GuestSyscallResult){.value = kernel_sigpending(task, args[0], args[1])};
    case 137: return (GuestSyscallResult){.value = signal_wait(task, sigtimedwait_guest, args)};
    case 138: return (GuestSyscallResult){.value = kernel_rt_sigqueueinfo(task, args[0], args[1], args[2])};
    case 139: return (GuestSyscallResult){.value = kernel_sigreturn(task)};
    case 140: return (GuestSyscallResult){.value = setpriority_guest(task, args)}; // setpriority
    case 141: return (GuestSyscallResult){.value = getpriority_guest(task, args)}; // getpriority
    case 143: return (GuestSyscallResult){.value = kernel_sys_setregid(task, args[0], args[1])};
    case 144: return (GuestSyscallResult){.value = kernel_sys_setgid(task, args[0])};
    case 145: return (GuestSyscallResult){.value = kernel_sys_setreuid(task, args[0], args[1])};
    case 146: return (GuestSyscallResult){.value = kernel_sys_setuid(task, args[0])};
    case 147: return (GuestSyscallResult){.value = kernel_sys_setresuid(task, args[0], args[1], args[2])};
    case 148: return (GuestSyscallResult){.value = kernel_sys_getresuid(task, args[0], args[1], args[2])};
    case 149: return (GuestSyscallResult){.value = kernel_sys_setresgid(task, args[0], args[1], args[2])};
    case 150: return (GuestSyscallResult){.value = kernel_sys_getresgid(task, args[0], args[1], args[2])};
    case 151: return (GuestSyscallResult){.value = kernel_sys_setfsuid(task, args[0])};
    case 152: return (GuestSyscallResult){.value = kernel_sys_setfsgid(task, args[0])};
    case 154: return (GuestSyscallResult){.value = job_control(task, JOB_SET_GROUP, args)};
    case 155: return (GuestSyscallResult){.value = job_control(task, JOB_GET_GROUP, args)};
    case 156: return (GuestSyscallResult){.value = job_control(task, JOB_GET_SESSION, args)};
    case 157: return (GuestSyscallResult){.value = job_control(task, JOB_SET_SESSION, args)};
    case 158: return (GuestSyscallResult){.value = kernel_sys_getgroups(task, args[0], args[1])};
    case 159: return (GuestSyscallResult){.value = kernel_sys_setgroups(task, args[0], args[1])};
    case 160: return (GuestSyscallResult){.value = uname_guest(task, (GuestAddress){args[0]}, "aarch64")};
    case 163: { // getrlimit
        if ((uint32_t)args[0] == LINUX_RLIMIT_CORE && kernel_process_table(task->process))
            return (GuestSyscallResult){.value = core_limit(task, 0, args[1])};
        const uint64_t limits[6] = {0, args[0], 0, args[1]};
        int64_t r = host_prlimit(task, limits);
        return (GuestSyscallResult){.value = r == -LINUX_ENOSYS ? prlimit_guest(task, limits) : r};
    }
    case 164: { // setrlimit
        if ((uint32_t)args[0] == LINUX_RLIMIT_CORE && kernel_process_table(task->process))
            return (GuestSyscallResult){.value = core_limit(task, args[1], 0)};
        const uint64_t limits[6] = {0, args[0], args[1], 0};
        int64_t r = host_prlimit(task, limits);
        return (GuestSyscallResult){.value = r == -LINUX_ENOSYS ? prlimit_guest(task, limits) : r};
    }
    case 165: return (GuestSyscallResult){.value = kernel_getrusage_guest(task, tasks_of(task)->usage, (int32_t)args[0], args[1])};
    case 153: return (GuestSyscallResult){.value = kernel_times_guest(task, tasks_of(task)->usage, args[0])};
    case 166: return (GuestSyscallResult){.value = file_call(task, KFILE_UMASK, args)};
    case 167: return (GuestSyscallResult){.value = prctl_task(task, args)};
    case 277: return (GuestSyscallResult){.value = kernel_seccomp(task, (uint32_t)args[0], (uint32_t)args[1], args[2])};
    case 168: return (GuestSyscallResult){.value = kernel_getcpu(task, args)};
    case 169: return (GuestSyscallResult){.value = kernel_clock_call(task, KERNEL_GETTIMEOFDAY, args)};
    case 170: return (GuestSyscallResult){.value = kernel_settimeofday_guest(task, args)};
    case 172: return (GuestSyscallResult){.value = kernel_getpid(task)};
    case 173: return (GuestSyscallResult){.value = kernel_getppid(task)};
    case 174: return (GuestSyscallResult){.value = kernel_sys_getid(task, KERNEL_GETUID)};
    case 175: return (GuestSyscallResult){.value = kernel_sys_getid(task, KERNEL_GETEUID)};
    case 176: return (GuestSyscallResult){.value = kernel_sys_getid(task, KERNEL_GETGID)};
    case 177: return (GuestSyscallResult){.value = kernel_sys_getid(task, KERNEL_GETEGID)};
    case 178: return (GuestSyscallResult){.value = kernel_gettid(task)};
    case 179: return (GuestSyscallResult){.value = sysinfo_guest(memory, args[0])};
    case 76: return (GuestSyscallResult){.value = file_call(task, KFILE_SPLICE, args)};
    case 77: return (GuestSyscallResult){.value = file_call(task, KFILE_TEE, args)};
    case 71: return (GuestSyscallResult){.value = file_call(task, KFILE_SENDFILE, args)};
    case 285: return (GuestSyscallResult){.value = file_call(task, KFILE_COPY_FILE_RANGE, args)};
    case 223: return (GuestSyscallResult){.value = file_call(task, KFILE_FADVISE, args)};
    case 213: return (GuestSyscallResult){.value = file_call(task, KFILE_READAHEAD, args)};
    case 92: return (GuestSyscallResult){.value = personality_guest(task, args[0])};
    case 186: case 187: case 188: case 189: // msgget, msgctl, msgrcv, msgsnd
    case 190: case 191: case 192: case 193: // semget, semctl, semtimedop, semop
    case 194: case 195: case 196: case 197: // shmget, shmctl, shmat, shmdt
        return (GuestSyscallResult){.value = sysv(task, (unsigned)(call->number - 186), args)};
    case 180: case 181: case 182: case 183: case 184: case 185: // mq_open ... mq_getsetattr
        return (GuestSyscallResult){.value = kernel_mqueue_call(task, table_of(task), (unsigned)(call->number - 180), args)};
    case 198: return (GuestSyscallResult){.value = socket_call(task, KSOCK_SOCKET, args)};
    case 199: return (GuestSyscallResult){.value = socket_call(task, KSOCK_SOCKETPAIR, args)};
    case 200: return (GuestSyscallResult){.value = socket_call(task, KSOCK_BIND, args)};
    case 201: return (GuestSyscallResult){.value = socket_call(task, KSOCK_LISTEN, args)};
    case 202: return (GuestSyscallResult){.value = socket_waits(task, KSOCK_ACCEPT4,
        (const uint64_t[6]){args[0], args[1], args[2]})};
    case 203: return (GuestSyscallResult){.value = socket_waits(task, KSOCK_CONNECT, args)};
    case 204: return (GuestSyscallResult){.value = socket_call(task, KSOCK_GETSOCKNAME, args)};
    case 205: return (GuestSyscallResult){.value = socket_call(task, KSOCK_GETPEERNAME, args)};
    case 206: return (GuestSyscallResult){.value = socket_waits(task, KSOCK_SENDTO, args)};
    case 207: return (GuestSyscallResult){.value = socket_waits(task, KSOCK_RECVFROM, args)};
    case 208: return (GuestSyscallResult){.value = socket_call(task, KSOCK_SETSOCKOPT, args)};
    case 209: return (GuestSyscallResult){.value = socket_call(task, KSOCK_GETSOCKOPT, args)};
    case 210: return (GuestSyscallResult){.value = socket_call(task, KSOCK_SHUTDOWN, args)};
    case 211: return (GuestSyscallResult){.value = socket_waits(task, KSOCK_SENDMSG, args)};
    case 212: return (GuestSyscallResult){.value = socket_waits(task, KSOCK_RECVMSG, args)};
    case 243: return (GuestSyscallResult){.value = socket_waits(task, KSOCK_RECVMMSG, args)};
    case 269: return (GuestSyscallResult){.value = socket_waits(task, KSOCK_SENDMMSG, args)};
    case 214: return (GuestSyscallResult){.value = brk_guest(task, args)};
    case 215: return (GuestSyscallResult){.value = munmap_guest(task, args[0], args[1])};
    case 216: return (GuestSyscallResult){.value = mremap_guest(task, args)};
    case 220: return (GuestSyscallResult){.value = clone_syscall(task, GUEST_AARCH64, args)};
    case 221: return (GuestSyscallResult){.value = execve_parking(task, args)};
    case 222: return (GuestSyscallResult){.value = mmap_guest(task, args)};
    case 226: return (GuestSyscallResult){.value = mprotect_guest(task, args)};
    case 227: return (GuestSyscallResult){.value = msync_guest(task, args)};
    case 228: return (GuestSyscallResult){.value = lock_memory(task, MLOCK, args)};
    case 229: return (GuestSyscallResult){.value = lock_memory(task, MUNLOCK, args)};
    case 230: return (GuestSyscallResult){.value = lock_memory(task, MLOCKALL, args)};
    case 231: return (GuestSyscallResult){.value = lock_memory(task, MUNLOCKALL, args)};
    case 232: return (GuestSyscallResult){.value = mincore_guest(task, args)};
    case 233: return (GuestSyscallResult){.value = madvise_guest(task, args)};
    case 284: return (GuestSyscallResult){.value = lock_memory(task, MLOCK2, args)};
    case 240: return (GuestSyscallResult){.value = kernel_rt_tgsigqueueinfo(task, args[0], args[1], args[2], args[3])};
    case 241: return (GuestSyscallResult){.value = kernel_perf_open(task, table_of(task), args)};
    case 242: return (GuestSyscallResult){.value = socket_waits(task, KSOCK_ACCEPT4, args)};
    case 260: return (GuestSyscallResult){.value = kernel_wait4(task, args)};
    case 261: {
        if ((uint32_t)args[1] == LINUX_RLIMIT_CORE && kernel_process_table(task->process))
            return (GuestSyscallResult){.value = prlimit_guest(task, args)};
        int64_t r = host_prlimit(task, args);
        return (GuestSyscallResult){.value = r == -LINUX_ENOSYS ? prlimit_guest(task, args) : r};
    }
    case 276: return (GuestSyscallResult){.value = file_call(task, KFILE_RENAMEAT, args)};
    case 286: return (GuestSyscallResult){.value = io_vectors_at(task, args, 0, 1)};
    case 287: return (GuestSyscallResult){.value = io_vectors_at(task, args, 1, 1)};
    case 278: return (GuestSyscallResult){.value = getrandom_guest(task, args)};
    case 279: return (GuestSyscallResult){.value = memfd_create(task, args)};
    case 291: return (GuestSyscallResult){.value = file_call(task, KFILE_STATX, args)};
    case 424: return (GuestSyscallResult){.value = kernel_pidfd_send_signal(task, table_of(task), args[0], args[1], args[2],
                                                                            args[3])};
    case 434: return (GuestSyscallResult){.value = kernel_pidfd_open(task, table_of(task), args[0], args[1])};
    case 435: return (GuestSyscallResult){.value = clone3_syscall(task, args)};
    case 436: return (GuestSyscallResult){.value = close_range_guest(task, args)};
    case 439: return (GuestSyscallResult){.value = file_call(task, KFILE_ACCESSAT, args)};
    case 441: return (GuestSyscallResult){.value = epoll_wait_guest(task, args, 8, EPOLL_PWAIT2)};
    case 437: return (GuestSyscallResult){.value = file_call(task, KFILE_OPENAT2, args)};
    case 452: return (GuestSyscallResult){.value = file_call(task, KFILE_FCHMODAT, args)};
    case 283:
        return (GuestSyscallResult){.value = kernel_sys_membarrier(task, (int32_t)args[0], (uint32_t)args[1])};
    // Explicitly unsupported modern syscalls with safe libc fallbacks:
    case 293: // rseq
    case 425: // io_uring_setup
    default:
        return (GuestSyscallResult){.value = -LINUX_ENOSYS};
    }
}

static GuestSyscallResult dispatch_x86_64(KernelTask *task,
                                          const GuestSyscall *call) {
    const GuestMemory *memory = task->process->memory;
    const uint64_t *args = call->args;
    switch (call->number) {
    case 0:  return (GuestSyscallResult){.value = read_write(task, call, 0)};
    case 1:  return (GuestSyscallResult){.value = read_write(task, call, 1)};
    case 2:  return (GuestSyscallResult){.value = file_call(task, KFILE_OPENAT,
        (const uint64_t[6]){(uint64_t)(int64_t)KERNEL_AT_FDCWD, args[0],
                            kernel_open_flags_from_x86_64(args[1]), args[2]})};
    case 3:  return (GuestSyscallResult){.value = close_guest(task, (int)(uint32_t)args[0])};
    case 4: case 6: return (GuestSyscallResult){.value = file_call(task, KFILE_STATAT,
        (const uint64_t[6]){(uint64_t)(int64_t)KERNEL_AT_FDCWD, args[0], args[1],
                            call->number == 6 ? KERNEL_AT_SYMLINK_NOFOLLOW : 0})};
    case 5:  return (GuestSyscallResult){.value = file_call(task, KFILE_FSTAT, args)};
    case 7:  return (GuestSyscallResult){.value = poll_guest(task, args, 0)};
    case 8:  return (GuestSyscallResult){.value = file_call(task, KFILE_LSEEK, args)};
    case 9:  return (GuestSyscallResult){.value = mmap_guest(task, args)};
    case 10: return (GuestSyscallResult){.value = mprotect_guest(task, args)};
    case 11: return (GuestSyscallResult){.value = munmap_guest(task, args[0], args[1])};
    case 12: return (GuestSyscallResult){.value = brk_guest(task, args)};
    // System V IPC, by x86-64's numbers.
    case 29: return (GuestSyscallResult){.value = sysv(task, KERNEL_SYSV_SHMGET, args)};
    case 30: return (GuestSyscallResult){.value = sysv(task, KERNEL_SYSV_SHMAT, args)};
    case 31: return (GuestSyscallResult){.value = sysv(task, KERNEL_SYSV_SHMCTL, args)};
    case 64: return (GuestSyscallResult){.value = sysv(task, KERNEL_SYSV_SEMGET, args)};
    case 65: return (GuestSyscallResult){.value = sysv(task, KERNEL_SYSV_SEMOP, args)};
    case 66: return (GuestSyscallResult){.value = sysv(task, KERNEL_SYSV_SEMCTL, args)};
    case 67: return (GuestSyscallResult){.value = sysv(task, KERNEL_SYSV_SHMDT, args)};
    case 68: return (GuestSyscallResult){.value = sysv(task, KERNEL_SYSV_MSGGET, args)};
    case 69: return (GuestSyscallResult){.value = sysv(task, KERNEL_SYSV_MSGSND, args)};
    case 70: return (GuestSyscallResult){.value = sysv(task, KERNEL_SYSV_MSGRCV, args)};
    case 71: return (GuestSyscallResult){.value = sysv(task, KERNEL_SYSV_MSGCTL, args)};
    case 220: return (GuestSyscallResult){.value = sysv(task, KERNEL_SYSV_SEMTIMEDOP, args)};
    case 240: case 241: case 242: case 243: case 244: case 245: // mq_open ... mq_getsetattr
        return (GuestSyscallResult){.value = kernel_mqueue_call(task, table_of(task), (unsigned)(call->number - 240), args)};
    case 13: return (GuestSyscallResult){.value = kernel_sigaction(task, args[0], args[1], args[2], args[3])};
    case 14: return (GuestSyscallResult){.value = kernel_sigprocmask(task, args[0], args[1], args[2], args[3])};
    case 15: return (GuestSyscallResult){.value = kernel_sigreturn(task)};
    case 16: return (GuestSyscallResult){.value = ioctl_guest(task, args)};
    case 17: return (GuestSyscallResult){.value = pread_pwrite(task, args, 0)};
    case 18: return (GuestSyscallResult){.value = pread_pwrite(task, args, 1)};
    case 19: return (GuestSyscallResult){.value = io_vectors(task, args, 0, -1, 0)};
    case 20: return (GuestSyscallResult){.value = io_vectors(task, args, 1, -1, 0)};
    case 21: return (GuestSyscallResult){.value = file_call(task, KFILE_ACCESSAT,
        (const uint64_t[6]){(uint64_t)(int64_t)KERNEL_AT_FDCWD, args[0], args[1]})};
    case 22: return (GuestSyscallResult){.value = pipe_call(task, args[0], 0)};
    case 23: return (GuestSyscallResult){.value = select_guest(task, args)};
    case 24: return (GuestSyscallResult){.value = sched_yield_guest(task)};
    case 25: return (GuestSyscallResult){.value = mremap_guest(task, args)};
    case 26: return (GuestSyscallResult){.value = msync_guest(task, args)};
    case 27: return (GuestSyscallResult){.value = mincore_guest(task, args)};
    case 28: return (GuestSyscallResult){.value = madvise_guest(task, args)};
    case 149: return (GuestSyscallResult){.value = lock_memory(task, MLOCK, args)};
    case 150: return (GuestSyscallResult){.value = lock_memory(task, MUNLOCK, args)};
    case 151: return (GuestSyscallResult){.value = lock_memory(task, MLOCKALL, args)};
    case 152: return (GuestSyscallResult){.value = lock_memory(task, MUNLOCKALL, args)};
    case 325: return (GuestSyscallResult){.value = lock_memory(task, MLOCK2, args)};
    case 32: return (GuestSyscallResult){.value = guest_fd_dup(table_of(task), (int)(uint32_t)args[0], 0, 0)};
    case 33: return (GuestSyscallResult){.value = dup2_guest(table_of(task), args)};
    case 34: return (GuestSyscallResult){.value = signal_wait(task, pause_guest, args)};
    case 35: return (GuestSyscallResult){.value = sleep_guest(task, args, 0)};
    case 36: return (GuestSyscallResult){.value = kernel_sys_getitimer(task, args[0], args[1])};
    case 37: return (GuestSyscallResult){.value = kernel_sys_alarm(task, args[0])};
    case 38: return (GuestSyscallResult){.value = kernel_sys_setitimer(task, args[0], args[1], args[2])};
    case 39: return (GuestSyscallResult){.value = kernel_getpid(task)};
    case 41: return (GuestSyscallResult){.value = socket_call(task, KSOCK_SOCKET, args)};
    case 42: return (GuestSyscallResult){.value = socket_waits(task, KSOCK_CONNECT, args)};
    case 43: return (GuestSyscallResult){.value = socket_waits(task, KSOCK_ACCEPT4,
        (const uint64_t[6]){args[0], args[1], args[2]})};
    case 44: return (GuestSyscallResult){.value = socket_waits(task, KSOCK_SENDTO, args)};
    case 45: return (GuestSyscallResult){.value = socket_waits(task, KSOCK_RECVFROM, args)};
    case 46: return (GuestSyscallResult){.value = socket_waits(task, KSOCK_SENDMSG, args)};
    case 47: return (GuestSyscallResult){.value = socket_waits(task, KSOCK_RECVMSG, args)};
    case 299: return (GuestSyscallResult){.value = socket_waits(task, KSOCK_RECVMMSG, args)};
    case 307: return (GuestSyscallResult){.value = socket_waits(task, KSOCK_SENDMMSG, args)};
    case 48: return (GuestSyscallResult){.value = socket_call(task, KSOCK_SHUTDOWN, args)};
    case 49: return (GuestSyscallResult){.value = socket_call(task, KSOCK_BIND, args)};
    case 50: return (GuestSyscallResult){.value = socket_call(task, KSOCK_LISTEN, args)};
    case 51: return (GuestSyscallResult){.value = socket_call(task, KSOCK_GETSOCKNAME, args)};
    case 52: return (GuestSyscallResult){.value = socket_call(task, KSOCK_GETPEERNAME, args)};
    case 53: return (GuestSyscallResult){.value = socket_call(task, KSOCK_SOCKETPAIR, args)};
    case 54: return (GuestSyscallResult){.value = socket_call(task, KSOCK_SETSOCKOPT, args)};
    case 55: return (GuestSyscallResult){.value = socket_call(task, KSOCK_GETSOCKOPT, args)};
    case 56: return (GuestSyscallResult){.value = clone_syscall(task, GUEST_X86_64, args)};
    case 57: case 58:
        return (GuestSyscallResult){.value = kernel_clone_guest(task, kernel_clone_fork(call->number == 58),
                                                         KERNEL_TASK_PROCESS)};
    case 59: return (GuestSyscallResult){.value = execve_parking(task, args)};
    case 60: return (GuestSyscallResult){.value = args[0] & 255, .exited = GUEST_EXIT_THREAD};
    case 61: return (GuestSyscallResult){.value = kernel_wait4(task, args)};
    case 101: {
        int error = kernel_policy_errno(kernel_policy_process(0, KERNEL_POLICY_PROCESS_TRACE));
        return (GuestSyscallResult){.value = error ? error : kernel_sys_ptrace(task, args)};
    }
    case 310: return (GuestSyscallResult){.value = kernel_sys_process_vm(task, args, 0)};
    case 311: return (GuestSyscallResult){.value = kernel_sys_process_vm(task, args, 1)};
    case 62: return (GuestSyscallResult){.value = kernel_kill(task, args[0], args[1])};
    case 63: return (GuestSyscallResult){.value = uname_guest(task, (GuestAddress){args[0]}, "x86_64")};
    case 72: return (GuestSyscallResult){.value = fcntl_guest(task, GUEST_X86_64, args)};
    case 73: return (GuestSyscallResult){.value = file_call(task, KFILE_FLOCK, args)};
    case 74: case 75: return (GuestSyscallResult){.value = file_call(task, KFILE_FSYNC, args)};
    case 76: return (GuestSyscallResult){.value = file_call(task, KFILE_TRUNCATE, args)};
    case 77: return (GuestSyscallResult){.value = file_call(task, KFILE_FTRUNCATE, args)};
    case 78: return (GuestSyscallResult){.value = file_call(task, KFILE_GETDENTS,
        (const uint64_t[6]){args[0], args[1], args[2], 1})}; // the old getdents
    case 79: return (GuestSyscallResult){.value = file_call(task, KFILE_GETCWD, args)};
    case 80: return (GuestSyscallResult){.value = file_call(task, KFILE_CHDIR, args)};
    case 81: return (GuestSyscallResult){.value = file_call(task, KFILE_FCHDIR, args)};
    case 82: return (GuestSyscallResult){.value = file_call(task, KFILE_RENAMEAT,
        (const uint64_t[6]){(uint64_t)(int64_t)KERNEL_AT_FDCWD, args[0],
                            (uint64_t)(int64_t)KERNEL_AT_FDCWD, args[1], 0})};
    case 83: return (GuestSyscallResult){.value = file_call(task, KFILE_MKDIRAT,
        (const uint64_t[6]){(uint64_t)(int64_t)KERNEL_AT_FDCWD, args[0], args[1]})};
    case 84: return (GuestSyscallResult){.value = file_call(task, KFILE_UNLINKAT,
        (const uint64_t[6]){(uint64_t)(int64_t)KERNEL_AT_FDCWD, args[0], KERNEL_AT_REMOVEDIR})};
    case 86: return (GuestSyscallResult){.value = file_call(task, KFILE_LINKAT,
        (const uint64_t[6]){(uint64_t)(int64_t)KERNEL_AT_FDCWD, args[0],
                            (uint64_t)(int64_t)KERNEL_AT_FDCWD, args[1], 0})};
    case 87: return (GuestSyscallResult){.value = file_call(task, KFILE_UNLINKAT,
        (const uint64_t[6]){(uint64_t)(int64_t)KERNEL_AT_FDCWD, args[0], 0})};
    case 88: return (GuestSyscallResult){.value = file_call(task, KFILE_SYMLINKAT,
        (const uint64_t[6]){args[0], (uint64_t)(int64_t)KERNEL_AT_FDCWD, args[1]})};
    case 89: return (GuestSyscallResult){.value = file_call(task, KFILE_READLINKAT,
        (const uint64_t[6]){(uint64_t)(int64_t)KERNEL_AT_FDCWD, args[0], args[1], args[2]})};
    case 85: return (GuestSyscallResult){.value = file_call(task, KFILE_OPENAT,
        (const uint64_t[6]){(uint64_t)(int64_t)KERNEL_AT_FDCWD, args[0],
                            KOPEN_WRONLY | KOPEN_CREAT | KOPEN_TRUNC, args[1]})}; // creat
    case 90: return (GuestSyscallResult){.value = file_call(task, KFILE_FCHMODAT,
        (const uint64_t[6]){(uint64_t)(int64_t)KERNEL_AT_FDCWD, args[0], args[1]})}; // chmod
    case 91: return (GuestSyscallResult){.value = file_call(task, KFILE_FCHMOD, args)};
    case 92: return (GuestSyscallResult){.value = file_call(task, KFILE_FCHOWNAT,
        (const uint64_t[6]){(uint64_t)(int64_t)KERNEL_AT_FDCWD, args[0], args[1], args[2], 0})}; // chown
    case 93: return (GuestSyscallResult){.value = file_call(task, KFILE_FCHOWN, args)};
    case 94: return (GuestSyscallResult){.value = file_call(task, KFILE_FCHOWNAT,
        (const uint64_t[6]){(uint64_t)(int64_t)KERNEL_AT_FDCWD, args[0], args[1], args[2], KERNEL_AT_SYMLINK_NOFOLLOW})}; // lchown
    case 95: return (GuestSyscallResult){.value = file_call(task, KFILE_UMASK, args)};
    case 96: return (GuestSyscallResult){.value = kernel_clock_call(task, KERNEL_GETTIMEOFDAY, args)};
    case 164: return (GuestSyscallResult){.value = kernel_settimeofday_guest(task, args)};
    case 97: { // getrlimit
        const uint64_t limits[6] = {0, args[0], 0, args[1]};
        return (GuestSyscallResult){.value = prlimit_guest(task, limits)};
    }
    case 98: return (GuestSyscallResult){.value = kernel_getrusage_guest(task, tasks_of(task)->usage, (int32_t)args[0], args[1])};
    case 100: return (GuestSyscallResult){.value = kernel_times_guest(task, tasks_of(task)->usage, args[0])};
    case 160: { // setrlimit: RLIMIT_CORE is kept, the others ignored (prlimit_guest)
        const uint64_t limits[6] = {0, args[0], args[1], 0};
        return (GuestSyscallResult){.value = prlimit_guest(task, limits)};
    }
    case 102: return (GuestSyscallResult){.value = kernel_sys_getid(task, KERNEL_GETUID)};
    case 104: return (GuestSyscallResult){.value = kernel_sys_getid(task, KERNEL_GETGID)};
    case 105: return (GuestSyscallResult){.value = kernel_sys_setuid(task, args[0])};
    case 106: return (GuestSyscallResult){.value = kernel_sys_setgid(task, args[0])};
    case 107: return (GuestSyscallResult){.value = kernel_sys_getid(task, KERNEL_GETEUID)};
    case 108: return (GuestSyscallResult){.value = kernel_sys_getid(task, KERNEL_GETEGID)};
    case 109: return (GuestSyscallResult){.value = job_control(task, JOB_SET_GROUP, args)};
    case 110: return (GuestSyscallResult){.value = kernel_getppid(task)};
    case 111: return (GuestSyscallResult){.value = job_control(task, JOB_GET_GROUP, (const uint64_t[6]){0})};
    case 112: return (GuestSyscallResult){.value = job_control(task, JOB_SET_SESSION, args)};
    case 113: return (GuestSyscallResult){.value = kernel_sys_setreuid(task, args[0], args[1])};
    case 114: return (GuestSyscallResult){.value = kernel_sys_setregid(task, args[0], args[1])};
    case 115: return (GuestSyscallResult){.value = kernel_sys_getgroups(task, args[0], args[1])};
    case 116: return (GuestSyscallResult){.value = kernel_sys_setgroups(task, args[0], args[1])};
    case 117: return (GuestSyscallResult){.value = kernel_sys_setresuid(task, args[0], args[1], args[2])};
    case 118: return (GuestSyscallResult){.value = kernel_sys_getresuid(task, args[0], args[1], args[2])};
    case 119: return (GuestSyscallResult){.value = kernel_sys_setresgid(task, args[0], args[1], args[2])};
    case 120: return (GuestSyscallResult){.value = kernel_sys_getresgid(task, args[0], args[1], args[2])};
    case 122: return (GuestSyscallResult){.value = kernel_sys_setfsuid(task, args[0])};
    case 123: return (GuestSyscallResult){.value = kernel_sys_setfsgid(task, args[0])};
    case 125: return (GuestSyscallResult){.value = kernel_sys_capget(task, args[0], args[1])};
    case 126: return (GuestSyscallResult){.value = kernel_sys_capset(task, args[0], args[1])};
    case 121: return (GuestSyscallResult){.value = job_control(task, JOB_GET_GROUP, args)};
    case 124: return (GuestSyscallResult){.value = job_control(task, JOB_GET_SESSION, args)};
    case 127: return (GuestSyscallResult){.value = kernel_sigpending(task, args[0], args[1])};
    case 128: return (GuestSyscallResult){.value = signal_wait(task, sigtimedwait_guest, args)};
    case 129: return (GuestSyscallResult){.value = kernel_rt_sigqueueinfo(task, args[0], args[1], args[2])};
    case 130: return (GuestSyscallResult){.value = signal_wait(task, sigsuspend_guest, args)};
    case 131: return (GuestSyscallResult){.value = kernel_sigaltstack(task, args[0], args[1])};
    case 132: return (GuestSyscallResult){.value = file_call(task, KFILE_UTIMENSAT,
        (const uint64_t[6]){(uint64_t)(int64_t)KERNEL_AT_FDCWD, args[0], args[1], 0, KERNEL_TIMES_UTIMBUF})}; // utime
    case 133: return (GuestSyscallResult){.value = file_call(task, KFILE_MKNODAT,
        (const uint64_t[6]){(uint64_t)(int64_t)KERNEL_AT_FDCWD, args[0], args[1], args[2]})};
    case 137: return (GuestSyscallResult){.value = file_call(task, KFILE_STATFS, args)};
    case 138: return (GuestSyscallResult){.value = file_call(task, KFILE_FSTATFS, args)};
    case 157: return (GuestSyscallResult){.value = prctl_task(task, args)};
    case 317: return (GuestSyscallResult){.value = kernel_seccomp(task, (uint32_t)args[0], (uint32_t)args[1], args[2])};
    // Scheduling, as on aarch64: what the guest set, kept per thread in the process table
    // (core/task/sys_sched.h).
    case 140: return (GuestSyscallResult){.value = getpriority_guest(task, args)}; // getpriority
    case 141: return (GuestSyscallResult){.value = setpriority_guest(task, args)}; // setpriority
    case 142: return (GuestSyscallResult){.value = kernel_sched_setscheduler(task, (int32_t)args[0], 0, args[1], 1)};
    case 144: return (GuestSyscallResult){.value = kernel_sched_setscheduler(task, (int32_t)args[0], (int32_t)args[1], args[2], 0)};
    case 143: return (GuestSyscallResult){.value = kernel_sched_getparam(task, (int32_t)args[0], args[1])};
    case 145: return (GuestSyscallResult){.value = kernel_sched_getscheduler(task, (int32_t)args[0])};
    case 146: return (GuestSyscallResult){.value = (args[0] == 1 || args[0] == 2) ? 99 : 0}; // sched_get_priority_max
    case 147: return (GuestSyscallResult){.value = (args[0] == 1 || args[0] == 2) ? 1 : 0};  // sched_get_priority_min
    case 203: return (GuestSyscallResult){.value = kernel_sched_setaffinity(task, args)};
    case 204: return (GuestSyscallResult){.value = kernel_sched_getaffinity(task, args)};
    case 309: return (GuestSyscallResult){.value = kernel_getcpu(task, args)};
    case 314: return (GuestSyscallResult){.value = kernel_sched_setattr(task, args)};
    case 315: return (GuestSyscallResult){.value = kernel_sched_getattr(task, args)};
    case 251: return (GuestSyscallResult){.value = kernel_ioprio_set(task, args)};
    case 252: return (GuestSyscallResult){.value = kernel_ioprio_get(task, args)};
    case 99: return (GuestSyscallResult){.value = sysinfo_guest(memory, args[0])};
    case 275: return (GuestSyscallResult){.value = file_call(task, KFILE_SPLICE, args)};
    case 276: return (GuestSyscallResult){.value = file_call(task, KFILE_TEE, args)};
    case 40: return (GuestSyscallResult){.value = file_call(task, KFILE_SENDFILE, args)};
    case 326: return (GuestSyscallResult){.value = file_call(task, KFILE_COPY_FILE_RANGE, args)};
    case 221: return (GuestSyscallResult){.value = file_call(task, KFILE_FADVISE, args)};
    case 187: return (GuestSyscallResult){.value = file_call(task, KFILE_READAHEAD, args)};
    case 135: return (GuestSyscallResult){.value = personality_guest(task, args[0])};
    case 158: return (GuestSyscallResult){.value = arch_prctl_guest(task, args)};
    case 154: return (GuestSyscallResult){.value = modify_ldt_guest(task, args)};
    case 165: return (GuestSyscallResult){.value = file_call(task, KFILE_MOUNT, args)};
    case 166: return (GuestSyscallResult){.value = file_call(task, KFILE_UMOUNT, args)};
    case 188: case 189: case 190: case 191: case 192: case 193: case 194: case 195: case 196: case 197:
    case 198: case 199:
        return (GuestSyscallResult){.value = xattr(task, call->number - 188, args)};
    case 161: return (GuestSyscallResult){.value = kernel_files_chroot(files_of(task), memory, args[0])};
    case 186: return (GuestSyscallResult){.value = kernel_gettid(task)};
    case 200: return (GuestSyscallResult){.value = kernel_tkill(task, args[0], args[1])};
    case 201: return (GuestSyscallResult){.value = kernel_clock_call(task, KERNEL_TIME, args)};
    case 202: return (GuestSyscallResult){.value = futex_guest(task, args)};
    case 213:
        if (!events_of(task) || !events_of(task)->create) return (GuestSyscallResult){.value = -LINUX_ENOSYS};
        if ((int)(uint32_t)args[0] <= 0) return (GuestSyscallResult){.value = -LINUX_EINVAL};
        return (GuestSyscallResult){.value = events_of(task)->create(table_of(task), 0)};
    case 217: return (GuestSyscallResult){.value = file_call(task, KFILE_GETDENTS,
        (const uint64_t[6]){args[0], args[1], args[2]})};
    case 218: return (GuestSyscallResult){.value = set_tid_address(task, args)};
    case 247: return (GuestSyscallResult){.value = kernel_waitid(task, table_of(task), args)};
    case 227: return (GuestSyscallResult){.value = kernel_clock_settime_guest(task, args)};
    case 103: return (GuestSyscallResult){.value = syslog_guest(task, args)};
    case 169: return reboot_guest(task, args);
    case 228: return (GuestSyscallResult){.value = kernel_clock_call(task, KERNEL_CLOCK_GETTIME, args)};
    case 229: return (GuestSyscallResult){.value = kernel_clock_call(task, KERNEL_CLOCK_GETRES, args)};
    case 230: return (GuestSyscallResult){.value = sleep_guest(task, args, 1)};
    case 231: return (GuestSyscallResult){.value = args[0] & 255, .exited = GUEST_EXIT_PROCESS};
    case 232: return (GuestSyscallResult){.value = epoll_wait_guest(task, args, 4, EPOLL_WAIT)};
    case 233: return (GuestSyscallResult){.value = epoll_control(task, args, 4)};
    case 234: return (GuestSyscallResult){.value = kernel_tgkill(task, args[0], args[1], args[2])};
    case 235: return (GuestSyscallResult){.value = file_call(task, KFILE_UTIMENSAT,
        (const uint64_t[6]){(uint64_t)(int64_t)KERNEL_AT_FDCWD, args[0], args[1], 0, KERNEL_TIMES_TIMEVAL})}; // utimes
    case 253: return (GuestSyscallResult){.value = inotify_init_guest(task, 0)};
    case 254: return (GuestSyscallResult){.value = inotify_add_watch_guest(task, (int)(uint32_t)args[0])};
    case 255: return (GuestSyscallResult){.value = inotify_rm_watch_guest(task, (int)(uint32_t)args[0])};
    case 257: return (GuestSyscallResult){.value = file_call(task, KFILE_OPENAT,
        (const uint64_t[6]){args[0], args[1], kernel_open_flags_from_x86_64(args[2]), args[3]})};
    case 258: return (GuestSyscallResult){.value = file_call(task, KFILE_MKDIRAT, args)};
    case 259: return (GuestSyscallResult){.value = file_call(task, KFILE_MKNODAT, args)};
    case 260: return (GuestSyscallResult){.value = file_call(task, KFILE_FCHOWNAT, args)};
    case 261: return (GuestSyscallResult){.value = file_call(task, KFILE_UTIMENSAT,
        (const uint64_t[6]){args[0], args[1], args[2], 0, KERNEL_TIMES_TIMEVAL})}; // futimesat
    case 262: return (GuestSyscallResult){.value = file_call(task, KFILE_STATAT, args)};
    case 263: return (GuestSyscallResult){.value = file_call(task, KFILE_UNLINKAT, args)};
    case 264: return (GuestSyscallResult){.value = file_call(task, KFILE_RENAMEAT,
        (const uint64_t[6]){args[0], args[1], args[2], args[3], 0})};
    case 265: return (GuestSyscallResult){.value = file_call(task, KFILE_LINKAT, args)};
    case 266: return (GuestSyscallResult){.value = file_call(task, KFILE_SYMLINKAT, args)};
    case 267: return (GuestSyscallResult){.value = file_call(task, KFILE_READLINKAT, args)};
    case 268: return (GuestSyscallResult){.value = file_call(task, KFILE_FCHMODAT,
        (const uint64_t[6]){args[0], args[1], args[2]})};
    case 269: return (GuestSyscallResult){.value = file_call(task, KFILE_ACCESSAT,
        (const uint64_t[6]){args[0], args[1], args[2]})};
    case 270: return (GuestSyscallResult){.value = pselect_guest(task, args)};
    case 271: return (GuestSyscallResult){.value = poll_guest(task, args, 1)};
    case 272: return (GuestSyscallResult){.value = kernel_sys_unshare(task, args[0])};
    case 273: return (GuestSyscallResult){.value = robust_list(task, 1, args)};
    case 274: return (GuestSyscallResult){.value = robust_list(task, 0, args)};
    case 280: return (GuestSyscallResult){.value = file_call(task, KFILE_UTIMENSAT,
        (const uint64_t[6]){args[0], args[1], args[2], args[3], KERNEL_TIMES_TIMESPEC})};
    case 281: return (GuestSyscallResult){.value = epoll_wait_guest(task, args, 4, EPOLL_PWAIT)};
    case 282: return (GuestSyscallResult){.value = signalfd_guest(task, args, 0)};
    case 283: return (GuestSyscallResult){.value = timerfd_call(task, 0, args)};
    case 284: return (GuestSyscallResult){.value = events_of(task) && events_of(task)->counter
        ? events_of(task)->counter(table_of(task), (uint32_t)args[0], 0) : -LINUX_ENOSYS};
    case 285: return (GuestSyscallResult){.value = file_call(task, KFILE_FALLOCATE, args)};
    case 286: return (GuestSyscallResult){.value = timerfd_call(task, 1, args)};
    case 287: return (GuestSyscallResult){.value = timerfd_call(task, 2, args)};
    case 288: return (GuestSyscallResult){.value = socket_waits(task, KSOCK_ACCEPT4, args)};
    case 289: return (GuestSyscallResult){.value = signalfd_guest(task, args, 1)};
    case 290: return (GuestSyscallResult){.value = events_of(task) && events_of(task)->counter
        ? events_of(task)->counter(table_of(task), (uint32_t)args[0], (uint32_t)args[1]) : -LINUX_ENOSYS};
    case 291: return (GuestSyscallResult){.value = events_of(task) && events_of(task)->create
        ? events_of(task)->create(table_of(task), (uint32_t)args[0]) : -LINUX_ENOSYS};
    case 292: return (GuestSyscallResult){.value = dup3_guest(table_of(task), args)};
    case 293: return (GuestSyscallResult){.value = pipe_call(task, args[0], args[1])};
    case 294: return (GuestSyscallResult){.value = inotify_init_guest(task, (uint32_t)args[0])};
    case 295: return (GuestSyscallResult){.value = io_vectors_at(task, args, 0, 0)};
    case 296: return (GuestSyscallResult){.value = io_vectors_at(task, args, 1, 0)};
    case 297: return (GuestSyscallResult){.value = kernel_rt_tgsigqueueinfo(task, args[0], args[1], args[2], args[3])};
    case 298: return (GuestSyscallResult){.value = kernel_perf_open(task, table_of(task), args)};
    case 302: return (GuestSyscallResult){.value = prlimit_guest(task, args)};
    case 316: return (GuestSyscallResult){.value = file_call(task, KFILE_RENAMEAT, args)};
    case 318: return (GuestSyscallResult){.value = getrandom_guest(task, args)};
    case 319: return (GuestSyscallResult){.value = memfd_create(task, args)};
    case 327: return (GuestSyscallResult){.value = io_vectors_at(task, args, 0, 1)};
    case 328: return (GuestSyscallResult){.value = io_vectors_at(task, args, 1, 1)};
    case 332: return (GuestSyscallResult){.value = file_call(task, KFILE_STATX, args)};
    case 424: return (GuestSyscallResult){.value = kernel_pidfd_send_signal(task, table_of(task), args[0], args[1], args[2],
                                                                            args[3])};
    case 434: return (GuestSyscallResult){.value = kernel_pidfd_open(task, table_of(task), args[0], args[1])};
    case 435: return (GuestSyscallResult){.value = clone3_syscall(task, args)};
    case 436: return (GuestSyscallResult){.value = close_range_guest(task, args)};
    case 222: return (GuestSyscallResult){.value = kernel_sys_timer_create(task, args[0], args[1], args[2])};
    case 223: return (GuestSyscallResult){.value = kernel_sys_timer_settime(task, args[0], args[1], args[2], args[3])};
    case 224: return (GuestSyscallResult){.value = kernel_sys_timer_gettime(task, args[0], args[1])};
    case 225: return (GuestSyscallResult){.value = kernel_sys_timer_getoverrun(task, args[0])};
    case 226: return (GuestSyscallResult){.value = kernel_sys_timer_delete(task, args[0])};
    case 439: return (GuestSyscallResult){.value = file_call(task, KFILE_ACCESSAT, args)};
    case 441: return (GuestSyscallResult){.value = epoll_wait_guest(task, args, 4, EPOLL_PWAIT2)};
    case 437: return (GuestSyscallResult){.value = file_call(task, KFILE_OPENAT2, args)};
    case 452: return (GuestSyscallResult){.value = file_call(task, KFILE_FCHMODAT, args)};
    case 324:
        return (GuestSyscallResult){.value = kernel_sys_membarrier(task, (int32_t)args[0], (uint32_t)args[1])};
    // Explicitly unsupported modern syscalls with safe libc fallbacks:
    case 334: // rseq
    case 425: // io_uring_setup
    default:
        return (GuestSyscallResult){.value = -LINUX_ENOSYS};
    }
}

typedef GuestSyscallResult (*Dispatch)(KernelTask *task, const GuestSyscall *call);

// A transfer on a descriptor that found it not ready (EAGAIN, or a connect under way): the file's
// readiness ended, which epoll's edge-triggered watches of host files count on
// (guest_file_note_drained).
static void note_drained(KernelTask *task, const GuestSyscall *call, unsigned flags) {
    if (!(flags & (KSYS_DRAIN_READ | KSYS_DRAIN_WRITE)) || !table_of(task)) return;
    int direction = (flags & KSYS_DRAIN_WRITE) != 0;
    // A reference: a close on another thread may let the file go meanwhile (core/fd/fd_table.h).
    GuestFileDescription *file = guest_fd_acquire(table_of(task), (int)(uint32_t)call->args[0]);
    if (!file) return;
    guest_file_note_drained(file, direction);
    const GuestFdResource *resource = guest_file_resource(file);
    KernelObjectId id;
    if (task && task->process && task->process->instance && resource->ops && resource->ops->poll_description &&
        resource->ops->poll_description(resource->metadata, 0, &id) > 0)
        kernel_host_ready_drained(task->process->instance, id, direction);
    guest_file_release(file);
}

// Runs a system call under the locks its entry in core/syscall_table.c names, and returns with
// them held: the host ends the call (kernel_syscall_exit) and then lets go of them
// (kernel_lock_release). A number the table does not list fails with ENOSYS under no lock. A
// thread that another thread's execve ends (KernelTask.exiting) ends instead of running the call
// or returning from it.
static inline __attribute__((always_inline)) GuestSyscallResult run_call(KernelTask *task,
                                                                         const GuestSyscall *call,
                                                                         GuestMachine machine, Dispatch dispatch) {
    KernelProcess *process = task->process;
    GuestSyscallResult result;
    KernelSyscallInfo info = kernel_syscall_info(machine, call->number);
    if (!(info.flags & KSYS_LISTED)) return (GuestSyscallResult){.value = -LINUX_ENOSYS};
    KernelLockClass cls = (info.flags & KSYS_ENDS_VFORK) && kernel_vfork_active(process)
                              ? KSYS_LOCK_ALL : (KernelLockClass)info.lock;
    // An occupied fixed range can be rejected while the mapping list is read-locked.
    const HostMem *mem = mem_of(task);
    if (machine == GUEST_X86_64 && call->number == 9 && mem->noreplace_collision &&
        (call->args[3] & LINUX_MAP_FIXED_NOREPLACE) && !task->locks_held) {
        kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
        if (task->exiting) return (GuestSyscallResult){.exited = GUEST_EXIT_THREAD};
        if (mem->noreplace_collision(task, call->args)) return (GuestSyscallResult){.value = -LINUX_EEXIST};
        kernel_lock_release(task);
    }
    kernel_lock_acquire(task, cls);
    kernel_seccomp_sync_creds(task);
    // KSYS_LOCK_PATH runs beside the others of its class only in a mount table that is the
    // namespace's as it is now, which the call may not bring up to date. Where it then reaches a
    // file system or an open file that does not allow it, it returns KERNEL_RESTART_EXCLUSIVE
    // before it changed anything (kernel_files_may_use, core/fd/files.h) and runs again holding
    // the tables alone.
    if (cls == KSYS_LOCK_PATH && kernel_lock_files_shared(task) &&
        (!files_of(task) || !kernel_files_current(files_of(task), process ? process->instance : NULL))) {
        kernel_lock_release(task);
        kernel_lock_acquire(task, cls = KSYS_LOCK_FD);
    }
    // M:1: the call parked through the scheduler, which ran other threads meanwhile; this is its
    // run again (core/sched/sched.h).
    kernel_park_resume(&task->park, task);
    result = task->exiting ? (GuestSyscallResult){0} : dispatch(task, call);
    if ((cls == KSYS_LOCK_PATH || cls == KSYS_LOCK_FILE) && result.value == KERNEL_RESTART_EXCLUSIVE &&
        !result.exited) {
        kernel_lock_release(task);
        kernel_lock_acquire(task, cls = KSYS_LOCK_FD);
        result = task->exiting ? (GuestSyscallResult){0} : dispatch(task, call);
    }
    // The call waits without its locks and runs again, whatever woke it: a signal, a timeout and
    // what it did before it parked are the call's to see (core/event/park.h).
    while (result.value == KERNEL_PARK && !result.exited) {
        kernel_lock_release(task);
        if (task->sched) {
            // M:1: no host thread may wait here. The call returns KERNEL_PARK with no lock held; the
            // host gives the thread back to its scheduler and calls the same call again once the
            // scheduler finds the wait over (refactor/36-scheduler.md).
            task->park.away = 1;
            return result;
        }
        kernel_park_wait(task);
        kernel_signal_recalc(task);
        kernel_lock_acquire(task, cls);
        kernel_park_settle(task);
        result = task->exiting ? (GuestSyscallResult){0} : dispatch(task, call);
    }
    if (kernel_park_busy(&task->park)) kernel_park_done(task);
    if (task->exiting && result.exited != GUEST_EXIT_PROCESS)
        result = (GuestSyscallResult){.value = 0, .exited = GUEST_EXIT_THREAD};
    if (result.value == -LINUX_EAGAIN || result.value == -LINUX_EINPROGRESS) note_drained(task, call, info.flags);
    // exit_group: the robust futexes of all its threads go before the host ends them together.
    // Its status is decided first: a signal that arrives while the host lets go of the process
    // ends it no more (kernel_process_group_exit).
    if (result.exited == GUEST_EXIT_PROCESS) {
        kernel_process_group_exit(process);
        kernel_process_robust_exit(process);
    }
    return result;
}

// Runs a system call that nothing watches: its thread's work word is 0 (core/task/observe.h).
static __attribute__((noinline)) GuestSyscallResult run_syscall(KernelTask *task,
                                                                const GuestSyscall *call, GuestMachine machine,
                                                                Dispatch dispatch) {
    task->regs = call->regs;
    kernel_current = task;
    return run_call(task, call, machine, dispatch);
}

// Runs a system call its thread's work word says more is to happen around (refactor/33-task-observe.md),
// in the order Linux's syscall_trace_enter and syscall_exit_work keep: seccomp's filters see it first;
// perf's tracepoints (core/perf/perf.h) see it enter and, unless it ended the thread, return; --trace
// prints it last.
static __attribute__((noinline)) GuestSyscallResult run_observed(KernelTask *task,
                                                                       const GuestSyscall *call, GuestMachine machine,
                                                                       Dispatch dispatch) {
    uint32_t work = kernel_observe_work(task);
    if (work & KERNEL_WORK_REFRESH) work = kernel_observe_refresh(task);
    task->regs = call->regs;
    kernel_current = task;
    GuestSyscallResult result;
    // A traced thread's call may stop for its tracer, or take a signal, before anything runs it,
    // seccomp included (as Linux's syscall_trace_enter), and again once seccomp let it run
    // (PTRACE_EVENT_EXIT, as Linux's do_exit): its way out does that, and the guest runs the call
    // again (core/task/ptrace.h).
    if ((work & KERNEL_WORK_PTRACE) && call->regs && kernel_ptrace_syscall_enter(task, call->number, call->args))
        return (GuestSyscallResult){.value = -LINUX_ENOSYS};
    if ((work & KERNEL_WORK_SYSCALL_USER_DISPATCH) &&
        kernel_syscall_user_dispatch_check(task, machine, call, &result)) {
        // Blocked (SIGSYS) or a bad selector (SIGSEGV): the call does not run. Checked before
        // seccomp, as the kernel checks it in syscall entry before the filters (57-windows.md).
    } else if ((work & KERNEL_WORK_SECCOMP) && !call->seccomp_checked && kernel_seccomp_check(task, machine, call, &result)) {
        result.seccomp_blocked = 1;
    } else if ((work & KERNEL_WORK_PTRACE) && call->regs && kernel_ptrace_syscall_run(task, machine, call->number, call->args)) {
        return (GuestSyscallResult){.value = -LINUX_ENOSYS}; // stops first, and runs again
    } else {
        int counted = (work & KERNEL_WORK_PERF) != 0;
        if (task->record.log)
            record_enter(task, machine == GUEST_AARCH64 ? REC_LINUX_ARM : REC_LINUX_X86,
                         (int)call->number, task->record.current.pc);
        if (counted) kernel_perf_syscall_enter(task, call);
        int64_t began = (work & KERNEL_WORK_TRACE) && linux_syscall_stats_period() ? kernel_clock_monotonic_ns() : -1;
        result = run_call(task, call, machine, dispatch);
        if (began >= 0 && result.value != KERNEL_PARK) {
            linux_syscall_stats_note(task, machine, call->number, kernel_clock_monotonic_ns() - began);
            if (result.exited) linux_syscall_stats_release(task); // its last line
        }
        if (task->record.log) record_return(task, result.value, result.exited);
        // A call parked through the scheduler (M:1) has not returned: its run again does.
        if (counted && !result.exited && result.value != KERNEL_PARK) kernel_perf_syscall_exit(task, call, result.value);
    }
    if ((work & KERNEL_WORK_TRACE) && result.value != KERNEL_PARK) linux_trace_syscall(machine, call, result);
    return result;
}

// Which runs a call: one word read before it, of its own thread's (core/task/observe.h).
static inline __attribute__((always_inline)) GuestSyscallResult run_any(KernelTask *task,
                                                                        const GuestSyscall *call,
                                                                        GuestMachine machine, Dispatch dispatch) {
    task->call = call; // for a sleep it begins (kernel_task_sleeping)
    GuestSyscallResult result = __builtin_expect(kernel_observe_work(task) != 0, 0)
                                    ? run_observed(task, call, machine, dispatch)
                                    : run_syscall(task, call, machine, dispatch);
    task->call = NULL;
    return result;
}

GuestSyscallResult linux_aarch64_syscall(KernelTask *task, const GuestSyscall *call) {
    return run_any(task, call, GUEST_AARCH64, dispatch_aarch64);
}

GuestSyscallResult linux_x86_64_syscall(KernelTask *task, const GuestSyscall *call) {
    return run_any(task, call, GUEST_X86_64, dispatch_x86_64);
}

// IA-32's int $0x80 (core/syscall_ia32.c): its numbers, under the locks of the x86-64 calls they are.
GuestSyscallResult linux_ia32_syscall(KernelTask *task, const GuestSyscall *call) {
    return run_any(task, call, GUEST_I386, kernel_ia32_dispatch);
}

// AArch32's svc #0 (core/syscall_aarch32.c): ARM's EABI numbers, under the locks of the AArch64 calls
// they are.
GuestSyscallResult linux_aarch32_syscall(KernelTask *task, const GuestSyscall *call) {
    return run_any(task, call, GUEST_AARCH32, kernel_aarch32_dispatch);
}

GuestSyscallResult kernel_x86_64_dispatch(KernelTask *task, const GuestSyscall *call) {
    return dispatch_x86_64(task, call);
}

GuestSyscallResult kernel_aarch64_dispatch(KernelTask *task, const GuestSyscall *call) {
    return dispatch_aarch64(task, call);
}

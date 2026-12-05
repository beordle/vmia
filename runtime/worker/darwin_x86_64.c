#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>
#include <mach/thread_act.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "abi/guest_abi.h"
#include "core/errno_map.h"
#include "core/event/futex.h"
#include "core/event/waiter.h"
#include "core/fd/files.h"
#include "core/host.h"
#include "core/task/clock.h"
#include "core/task/sys_task.h"
#include "core/task/seccomp.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_process.h"
#include "core/task/sys_signal.h"
#include "core/task/task.h"
#include "host/darwin/guest_services.h"
#include "host/darwin/program_x86_64.h"
#include "host/darwin/shadow_x86_64.h"
#include "host/darwin/signal_mailbox.h"
#include "host/darwin/unix_message.h"
#include "host/posix/dir_fs.h"
#include "host/posix/host_events.h"
#include "host/posix/host_file.h"
#include "host/posix/interval_timer.h"

extern char **environ;

static GuestMemory memory;
static DarwinX86Memory address_space;
static GuestFdTable descriptors;
static KernelFiles files;
static DirFs root;
static DirFs volume;
static KernelBuiltinMounts builtin;
static GuestCpuModel model;
static int vfork_done = -1;
static _Thread_local GuestAddress exec_entry, exec_stack;
static _Thread_local uint64_t clear_child_tid;
static _Thread_local X86ThreadState *active_state;
static KernelFutexTable futexes;
static int thread_polling;
static pid_t guest_session, guest_group;
static KernelProcess process = {.machine = GUEST_X86_64, .abi = &guest_abi_x86_64, .memory = &memory};
static KernelTask task = {.process = &process};
static pthread_t main_thread;

typedef struct {
    KernelTask task;
    pthread_t native;
    X86ThreadState state;
    DarwinX86ThreadStacks stacks;
    sigjmp_buf exit;
    uint64_t clear_tid;
} DarwinGuestThread;

static _Thread_local sigjmp_buf *guest_exit;

static void reset_shadow(int polling) {
    x86_shadow_reset_with_polling(polling);
    thread_polling = polling;
}

static pthread_t *native_thread(KernelTask *thread) {
    return thread == &task ? &main_thread : &((DarwinGuestThread *)thread)->native;
}

void darwin_x86_interrupt_thread(KernelTask *thread) {
    if (thread != kernel_current) pthread_kill(*native_thread(thread), SIGURG);
}

int darwin_x86_post_local_signal(KernelProcess *target_process, HostSignalTarget kind, int32_t target,
                                 const LinuxSignalfdSiginfo *info) {
    KernelTask *receiver = target_process->tasks;
    if (kind == HOST_SIGNAL_THREAD) {
        while (receiver && receiver->tid != target) receiver = receiver->next_task;
    } else if (info->ssi_signo) {
        uint64_t bit = UINT64_C(1) << (info->ssi_signo - 1);
        KernelTask *chosen = NULL;
        for (KernelTask *thread = receiver; thread; thread = thread->next_task) {
            if (thread->signal_mask & bit) continue;
            if (!chosen || thread->tid == target) chosen = thread;
            if (thread->tid == target) break;
        }
        if (chosen) receiver = chosen;
    }
    if (!receiver) return -LINUX_ESRCH;
    if (!info->ssi_signo) return 0;
    int error = kernel_signal_post(target_process, receiver, kind, info);
    if (!error && kernel_signal_deliverable(receiver)) kernel_task_interrupt(receiver);
    return error;
}

int64_t darwin_x86_send_signal(KernelTask *sender, HostSignalTarget kind, int32_t target, int32_t group,
                              const LinuxSignalfdSiginfo *info) {
    if (kind != HOST_SIGNAL_PROCESS && kind != HOST_SIGNAL_THREAD) return -LINUX_ENOSYS;
    kernel_lock_acquire(sender, KSYS_LOCK_SIGNAL);
    if ((kind == HOST_SIGNAL_PROCESS && target == process.pid) ||
        (kind == HOST_SIGNAL_THREAD && group == process.pid))
        return darwin_x86_post_local_signal(&process, kind, target, info);
    if (kind == HOST_SIGNAL_THREAD && !group) {
        int status = darwin_x86_post_local_signal(&process, kind, target, info);
        if (status != -LINUX_ESRCH) return status;
    }
    return darwin_signal_mailbox_post(sender, guest_session, kind, target, group, info);
}

void darwin_x86_lock_memory(void) {
    if (!kernel_current || !(kernel_current->locks_held & (KERNEL_HELD_MM_READ | KERNEL_HELD_MM_WRITE)))
        kernel_rwlock_read_lock(&process.locks.mm);
}

void darwin_x86_unlock_memory(void) {
    if (!kernel_current || !(kernel_current->locks_held & (KERNEL_HELD_MM_READ | KERNEL_HELD_MM_WRITE)))
        kernel_rwlock_read_unlock(&process.locks.mm);
}

void darwin_x86_deliver_signal(X86ThreadState *state, const X86ShadowSignal *event) {
    KernelTask *current = kernel_current;
    if (!current) return;
    if (event && !event->precise) {
        fprintf(stderr, "elfrun: x86-64 fault inside translated code at address %#llx\n",
                (unsigned long long)event->address);
        darwin_x86_default_signal(event->signal);
    }
    GuestContext regs;
    x86_shadow_save_context(&regs, state);
    kernel_lock_acquire(current, KSYS_LOCK_SIGNAL);
    current->regs = &regs;
    if (event) {
        X86ShadowSignal fault = *event;
        darwin_x86_fault_context(&regs, &fault);
        if (fault.signal == 7 && fault.code == 2) {
            size_t index;
            if (mm_find_region(&memory, fault.address, &index) &&
                !(memory.regions[index].permissions & (GUEST_READ | GUEST_WRITE | GUEST_EXEC))) {
                // Darwin can report BUS_ADRERR on a protected mapping. Linux reports
                // SEGV_ACCERR for the same memory access.
                fault.signal = 11;
                fault.code = 2;
                regs.error |= 1;
            }
        }
        kernel_signal_fault(current, fault.signal, fault.code, fault.address);
    }
    else kernel_signal_deliver(current);
    current->regs = NULL;
    kernel_lock_release(current);
    x86_shadow_load_context(state, &regs);
}

static void futex_block(void *context) { kernel_block_begin(context); }
static void futex_resume(void *context) { kernel_block_end(context); }

static void end_guest_thread(KernelTask *current) {
    uint32_t zero = 0;
    if (clear_child_tid && !guest_copy_out(&memory, clear_child_tid, &zero, sizeof(zero)))
        kernel_futex_wake_word(&futexes, &memory, clear_child_tid, 1);
    darwin_signal_mailbox_remove(process.pid, current->tid);
    kernel_task_unlink(current);
    kernel_seccomp_clear(current);
}

static void *start_thread(void *argument) {
    DarwinGuestThread *thread = argument;
    guest_exit = &thread->exit;
    kernel_current = &thread->task;
    clear_child_tid = thread->clear_tid;
    if (darwin_x86_shadow_thread_stacks(&thread->state, &thread->stacks)) _exit(126);
    // The parent's clone syscall writes the tid words while holding these same locks.
    kernel_lock_acquire(&thread->task, KSYS_LOCK_ALL);
    // A signal can already be queued while the host thread is installing its stacks.
    if (kernel_signal_deliverable(&thread->task)) x86_shadow_request_safe_point(&thread->state);
    kernel_lock_release(&thread->task);
    if (!sigsetjmp(thread->exit, 0))
        darwin_x86_shadow_run_thread(&thread->state);
    darwin_x86_shadow_release_stacks(&thread->stacks);
    free(thread);
    return NULL;
}

static int64_t clone_thread(KernelTask *current, const uint64_t args[6]) {
    if (!active_state || !args[1] || (args[0] & KERNEL_CLONE_SETTLS && args[4] >= (UINT64_C(1) << 47)))
        return -LINUX_EINVAL;
    int32_t tid = darwin_signal_mailbox_tid();
    if (tid < 0) return tid;
    DarwinGuestThread *thread = calloc(1, sizeof(*thread));
    if (!thread) return -LINUX_ENOMEM;
    kernel_task_clone(&thread->task, current);
    thread->task.tid = tid;
    thread->clear_tid = args[0] & KERNEL_CLONE_CHILD_CLEARTID ? args[3] : 0;
    x86_shadow_thread_clone(&thread->state, active_state, NULL, args[1]);
    if (args[0] & KERNEL_CLONE_SETTLS) thread->state.fs_base = args[4];
    int error = darwin_signal_mailbox_add(&thread->task, guest_session);
    if (error) {
        kernel_seccomp_clear(&thread->task);
        free(thread);
        return error;
    }
    kernel_task_link(&thread->task);
    error = pthread_create(&thread->native, NULL, start_thread, thread);
    if (error) {
        darwin_signal_mailbox_remove(process.pid, tid);
        kernel_task_unlink(&thread->task);
        kernel_seccomp_clear(&thread->task);
        free(thread);
        return -linux_errno_from_posix(error);
    }
    pthread_detach(thread->native);
    // The new thread must acquire the clone syscall's locks before it can enter translated code.
    // Until the first clone, self-signals take effect on syscall return.
    if (!thread_polling) reset_shadow(1);
    return tid;
}

static int64_t process_id(void) { return process.pid; }
static int64_t parent_id(void) { return getppid(); }

static int random_bytes(void *buffer, size_t size) {
    arc4random_buf(buffer, size);
    return 0;
}

static int local_socket_path(enum GuestLocalOperation op, int fd, const char *path, char *name) {
    if (op == GUEST_LOCAL_NAME) {
        const char *relative = kernel_path_below(path, root.host_path);
        if (!relative) return ENOENT;
        int length = snprintf(name, GUEST_UNIX_PATH, "/%s", relative);
        return length < 0 || length >= GUEST_UNIX_PATH ? ENAMETOOLONG : 0;
    }
    if (!files.cwd.mount) return EOPNOTSUPP;
    // The standalone worker has no abstract listeners. Clients such as libxcb
    // fall back to pathname sockets when the abstract name has no listener.
    if (path[0] == '@') return op == GUEST_LOCAL_CONNECT ? ECONNREFUSED : EOPNOTSUPP;
    KernelPath target;
    int error = kernel_path_resolve(&files, KERNEL_AT_FDCWD, path,
                                    op == GUEST_LOCAL_CONNECT ? KERNEL_PATH_FOLLOW : 0, &target);
    if (error) {
        if (error == -LINUX_ELOOP) return ELOOP;
        if (error == -LINUX_ENAMETOOLONG) return ENAMETOOLONG;
        if (error == -LINUX_ENOTDIR) return ENOTDIR;
        if (error == -LINUX_EACCES) return EACCES;
        return ENOENT;
    }
    if (target.mount->ops != &dir_fs_ops || target.trailing_slash || !*target.rest)
        error = ENOENT;
    else if (op == GUEST_LOCAL_BIND && (target.mount->flags & KERNEL_MOUNT_READ_ONLY))
        error = EROFS;
    else {
        char directory[PATH_MAX];
        if (fcntl((int)target.node.handle, F_GETPATH, directory) < 0) error = errno;
        else if (!kernel_path_below(directory, ((const DirFs *)target.mount->fs)->host_path)) error = ENOENT;
        else {
            struct sockaddr_un address = {.sun_family = AF_UNIX};
            int length = snprintf(address.sun_path, sizeof(address.sun_path), "%s/%s", directory, target.rest);
            if (length < 0 || (size_t)length >= sizeof(address.sun_path)) error = ENAMETOOLONG;
            else {
                address.sun_len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + length + 1);
                int result = op == GUEST_LOCAL_BIND ? bind(fd, (struct sockaddr *)&address, address.sun_len)
                                                    : connect(fd, (struct sockaddr *)&address, address.sun_len);
                if (result < 0) error = errno;
                else if (op == GUEST_LOCAL_BIND) kernel_path_changed(&target);
            }
        }
    }
    kernel_path_release(&target);
    return error;
}

static int import_unix_file(int fd, mode_t mode, GuestFdResource *resource) {
    const DirFs *owner = NULL;
    if (S_ISDIR(mode) || S_ISREG(mode)) {
        char path[PATH_MAX];
        if (fcntl(fd, F_GETPATH, path) >= 0) {
            if (volume.host_path[0] && kernel_path_below(path, volume.host_path)) owner = &volume;
            else if (root.host_path[0] && kernel_path_below(path, root.host_path)) owner = &root;
        }
        if (S_ISDIR(mode) && !owner) {
            close(fd);
            return -LINUX_EXDEV;
        }
    }
    return host_file_open(fd, owner, &kernel_block_hooks, resource);
}

static const GuestSockets sockets = {
    .memory = &memory, .files = &descriptors, .kernel_files = &files,
    .unlock = kernel_block_begin_current, .lock = kernel_block_end_current, .local_path = local_socket_path,
};

static int64_t exec_program(KernelTask *current, const uint64_t args[6]) {
    if (process.tasks != current || current->next_task) return -LINUX_EBUSY;
    KernelProgram next = {0};
    GuestMemory next_memory = {.page_size = memory.page_size};
    DarwinX86Memory next_space = {0};
    GuestAddress entry, stack;
    int error = kernel_exec_copy(&files, &memory, args[0], args[1], args[2], &next.exec);
    if (!error) error = kernel_program_prepare(&files, GUEST_X86_64, &next);
    if (!error) error = darwin_x86_memory_init(&next_space, &next_memory);
    if (!error && darwin_x86_program_load(&next_space, &next, &model, &entry, &stack))
        error = -LINUX_ENOMEM;
    if (error) {
        darwin_x86_memory_destroy(&next_space);
        kernel_program_release(&next);
        return error;
    }

    // The replacement is fully mapped. Keep the process and its descriptors, then release the
    // old program after the engine has dropped the translations that refer to it.
    kernel_process_exec(current, &next.exec);
    guest_fd_close_on_exec(&descriptors);
    kernel_signal_on_exec(current);
    kernel_program_show(&builtin, &next);
    kernel_program_release(&next);
    reset_shadow(thread_polling);
    darwin_x86_memory_destroy(&address_space);
    memory = next_memory;
    address_space = next_space;
    address_space.space.memory = &memory;
    address_space.space.context = &address_space;
    clear_child_tid = 0;
    if (vfork_done >= 0) {
        close(vfork_done);
        vfork_done = -1;
    }
    exec_entry = entry;
    exec_stack = stack;
    return 0;
}

static int64_t fork_guest(KernelTask *current, const uint64_t args[6]) {
    if (!current->regs || (args[0] & KERNEL_CSIGNAL) != 17) return -LINUX_ENOSYS;
    int wait_exec = (args[0] & KERNEL_CLONE_VFORK) != 0;
    int ready[2];
    if (pipe(ready)) return -linux_errno_from_posix(errno);
    x86_shadow_lock();
    pid_t child = fork();
    int fork_error = errno;
    if (!child) x86_shadow_thread_alone(active_state);
    x86_shadow_unlock();
    if (child < 0) {
        close(ready[0]);
        close(ready[1]);
        return -linux_errno_from_posix(fork_error);
    }
    if (!child) {
        if (vfork_done >= 0) close(vfork_done);
        close(ready[0]);
        vfork_done = wait_exec ? ready[1] : -1;
        process.pid = current->tid = getpid();
        *native_thread(current) = pthread_self();
        kernel_seccomp_after_fork(&process, current);
        kernel_task_alone(current);
        process.locks = (KernelLocks){.mode = KERNEL_LOCKS_FINE};
        kernel_locks_after_fork(current);
        kernel_futex_reset_after_fork(&futexes);
        kernel_signal_on_fork(current);
        kernel_files_after_fork(&files, 1);
        reset_shadow(1);
        if (darwin_signal_mailbox_start(current, guest_session)) _exit(126);
        // A child is visible to peer signal senders before fork returns in the parent.
        char ready_byte = 1;
        while (write(ready[1], &ready_byte, 1) < 0 && errno == EINTR) {}
        if (!wait_exec) close(ready[1]);
        clear_child_tid = args[0] & KERNEL_CLONE_CHILD_CLEARTID ? args[3] : 0;
        if (args[1]) process.abi->set_stack_pointer(current->regs, args[1]);
        if (args[0] & KERNEL_CLONE_SETTLS) darwin_x86_arch_prctl(&memory, 0x1002, args[4]);
        return 0;
    }
    kernel_files_after_fork(&files, 0);
    if (!thread_polling) reset_shadow(1);
    close(ready[1]);
    char byte;
    ssize_t count;
    kernel_block_begin(current);
    do count = read(ready[0], &byte, 1); while (count < 0 && errno == EINTR);
    if (count > 0 && wait_exec)
        while (read(ready[0], &byte, 1) < 0 && errno == EINTR) {}
    kernel_block_end(current);
    close(ready[0]);
    return child;
}

enum { RUSAGE_WORDS = 18 };

static int copy_resource_usage(uint64_t address, const struct rusage *usage) {
    const int64_t values[RUSAGE_WORDS] = {
        usage->ru_utime.tv_sec, usage->ru_utime.tv_usec, usage->ru_stime.tv_sec, usage->ru_stime.tv_usec,
        usage->ru_maxrss / 1024, usage->ru_ixrss, usage->ru_idrss, usage->ru_isrss, usage->ru_minflt,
        usage->ru_majflt, usage->ru_nswap, usage->ru_inblock, usage->ru_oublock, usage->ru_msgsnd,
        usage->ru_msgrcv, usage->ru_nsignals, usage->ru_nvcsw, usage->ru_nivcsw,
    };
    return guest_copy_out(&memory, address, values, sizeof(values));
}

static int read_thread_usage(pthread_t native, thread_basic_info_data_t *info) {
    mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
    return thread_info(pthread_mach_thread_np(native), THREAD_BASIC_INFO,
                       (thread_info_t)info, &count) == KERN_SUCCESS;
}

static uint64_t usage_time_ns(uint64_t seconds, uint64_t microseconds) {
    return seconds * UINT64_C(1000000000) + microseconds * 1000;
}

static int proc_cpu_times(int32_t tid, uint64_t *user_ns, uint64_t *system_ns) {
    if (!tid) {
        struct rusage usage;
        if (getrusage(RUSAGE_SELF, &usage)) return 0;
        *user_ns = usage_time_ns(usage.ru_utime.tv_sec, usage.ru_utime.tv_usec);
        *system_ns = usage_time_ns(usage.ru_stime.tv_sec, usage.ru_stime.tv_usec);
        return 1;
    }

    // Procfs lookup and generation run under the VFS locks, which also protect the task list.
    for (KernelTask *entry = process.tasks; entry; entry = entry->next_task) {
        if (entry->tid != tid) continue;
        thread_basic_info_data_t info;
        if (!read_thread_usage(*native_thread(entry), &info)) return 0;
        *user_ns = usage_time_ns(info.user_time.seconds, info.user_time.microseconds);
        *system_ns = usage_time_ns(info.system_time.seconds, info.system_time.microseconds);
        return 1;
    }
    return 0;
}

static int resource_usage(int32_t who, uint64_t address) {
    enum { LINUX_RUSAGE_THREAD = 1 };
    struct rusage usage = {0};
    switch (who) {
    case LINUX_RUSAGE_THREAD: {
        // Use Mach's per-thread CPU times and preserve rusage's process-wide peak RSS.
        // Counters unavailable for an individual Darwin thread remain zero.
        struct rusage process_usage;
        if (getrusage(RUSAGE_SELF, &process_usage) < 0) return -linux_errno_from_posix(errno);
        thread_basic_info_data_t info;
        if (!read_thread_usage(pthread_self(), &info)) return -LINUX_EIO;
        usage.ru_utime = (struct timeval){info.user_time.seconds, info.user_time.microseconds};
        usage.ru_stime = (struct timeval){info.system_time.seconds, info.system_time.microseconds};
        usage.ru_maxrss = process_usage.ru_maxrss;
        break;
    }
    case RUSAGE_SELF:
    case RUSAGE_CHILDREN:
        if (getrusage(who, &usage) < 0) return -linux_errno_from_posix(errno);
        break;
    default: return -LINUX_EINVAL;
    }
    return copy_resource_usage(address, &usage);
}

static int64_t wait_guest(const uint64_t args[6]) {
    if (args[2] & ~UINT64_C(0x4000000b)) return -LINUX_EINVAL;
    int flags = 0, status;
    size_t usage_size = RUSAGE_WORDS * sizeof(int64_t);
    if ((args[1] && guest_memory_prefix(&memory, (GuestAddress){args[1]}, sizeof(status), GUEST_WRITE) != sizeof(status)) ||
        (args[3] && guest_memory_prefix(&memory, (GuestAddress){args[3]}, usage_size, GUEST_WRITE) != usage_size))
        return -LINUX_EFAULT;
    if (args[2] & 1) flags |= WNOHANG;
    if (args[2] & 2) flags |= WUNTRACED;
    if (args[2] & 8) flags |= WCONTINUED;
    struct rusage ru = {0};
    kernel_block_begin_current();
    pid_t child = wait4((pid_t)args[0], &status, flags, args[3] ? &ru : NULL);
    int error = errno;
    kernel_block_end_current();
    if (child < 0) return -linux_errno_from_posix(error);
    if (!child) return 0;
    if (WIFEXITED(status) || WIFSIGNALED(status)) {
        kernel_lock_acquire(kernel_current, KSYS_LOCK_SIGNAL);
        darwin_signal_mailbox_remove(child, 0);
    }
    if (WIFCONTINUED(status)) status = 0xffff;
    else if (WIFSIGNALED(status)) status = darwin_darwin_to_linux_sig(WTERMSIG(status)) | (WCOREDUMP(status) ? 128 : 0);
    else if (WIFSTOPPED(status)) status = (darwin_darwin_to_linux_sig(WSTOPSIG(status)) << 8) | 0x7f;
    if (args[1]) guest_copy_out(&memory, args[1], &status, sizeof(status));
    if (args[3]) copy_resource_usage(args[3], &ru);
    return child;
}

static int64_t pipe_guest(uint64_t address, uint64_t flags) {
    enum { NONBLOCK = 0x800, CLOEXEC = 0x80000 };
    if (flags & ~(uint64_t)(NONBLOCK | CLOEXEC)) return -LINUX_EINVAL;
    int native[2], guest[2];
    if (guest_memory_prefix(&memory, (GuestAddress){address}, sizeof(guest), GUEST_WRITE) != sizeof(guest))
        return -LINUX_EFAULT;
    if (pipe(native)) return -linux_errno_from_posix(errno);
    for (size_t i = 0; i < 2; ++i) {
        GuestFdResource resource;
        int error = 0;
        if (fcntl(native[i], F_SETFD, FD_CLOEXEC) || ((flags & NONBLOCK) && fcntl(native[i], F_SETFL, O_NONBLOCK))) {
            error = -linux_errno_from_posix(errno);
            close(native[i]);
        } else if (!(error = host_file_open(native[i], NULL, &kernel_block_hooks, &resource))) {
            guest[i] = guest_fd_add(&descriptors, resource, flags & CLOEXEC ? GUEST_FD_CLOEXEC : 0);
            if (guest[i] < 0) error = guest[i];
        }
        if (error) {
            if (i) guest_fd_close(&descriptors, guest[0]);
            else close(native[1]);
            return error;
        }
    }
    return guest_copy_out(&memory, address, guest, sizeof(guest));
}

static int64_t sleep_clock_ns(uint32_t clock) {
    if (clock == KERNEL_CLOCK_REALTIME) return kernel_clock_realtime_ns();
    if (clock == KERNEL_CLOCK_BOOTTIME)
        return (int64_t)clock_gettime_nsec_np(CLOCK_MONOTONIC) + kernel_clock_offset_ns();
    return kernel_clock_monotonic_ns();
}

static int64_t sleep_guest(KernelTask *current, uint32_t clock, uint32_t flags,
                           uint64_t request, uint64_t remainder) {
    enum { ABSTIME = 1, NANOSECONDS = 1000000000, CLOCK_RECHECK_NS = 100000000 };
    if (flags & ~ABSTIME) return -LINUX_EINVAL;
    if (clock != KERNEL_CLOCK_REALTIME && clock != KERNEL_CLOCK_MONOTONIC && clock != KERNEL_CLOCK_BOOTTIME)
        return -LINUX_EINVAL;
    int absolute = flags & ABSTIME;
    if (!absolute && clock == KERNEL_CLOCK_REALTIME) clock = KERNEL_CLOCK_MONOTONIC;

    const GuestMemory *guest = current->process->memory;
    int64_t value[2];
    if (guest_copy_in(guest, request, value, sizeof(value))) return -LINUX_EFAULT;
    if (value[0] < 0 || value[1] < 0 || value[1] >= NANOSECONDS) return -LINUX_EINVAL;
    int64_t origin = absolute ? 0 : sleep_clock_ns(clock);
    int64_t limit = INT64_MAX - origin - value[1];
    int64_t deadline = value[0] > limit / NANOSECONDS ? INT64_MAX : origin + value[0] * NANOSECONDS + value[1];

    KernelProcess *process = current->process;
    for (;;) {
        // Taking the generation before checking pending signals closes the wake-before-wait race.
        uint32_t seen = atomic_load_explicit(&process->signal_events, memory_order_acquire);
        int64_t now = sleep_clock_ns(clock);
        if (now >= deadline) return 0;
        int64_t left = deadline - now;
        if (kernel_signal_deliverable(current)) {
            const int64_t remaining[] = {left / NANOSECONDS, left % NANOSECONDS};
            if (!absolute && remainder && guest_copy_out(guest, remainder, remaining, sizeof(remaining)))
                return -LINUX_EFAULT;
            return -LINUX_EINTR;
        }
        // The host wait uses a monotonic timeout. Recheck wall time and time across suspend.
        if (clock != KERNEL_CLOCK_MONOTONIC && left > CLOCK_RECHECK_NS) left = CLOCK_RECHECK_NS;
        process->host->thread->wait_signal(process, seen, &left);
    }
}

static int64_t operation(KernelTask *current, GuestOperation op, const uint64_t args[6]) {
    if (op == GUEST_SENDMSG || op == GUEST_RECVMSG) {
        const GuestFdResource *resource = guest_fd_get(&descriptors, (int)(uint32_t)args[0]);
        if (resource && guest_socket_is_local(*resource))
            return darwin_unix_message(&sockets, op, args, import_unix_file);
    }
    if (op >= GUEST_SOCKET && op <= GUEST_SENDMMSG) return guest_socket_operation(&sockets, op, args);
    switch (op) {
    case GUEST_ARCH_PRCTL: return darwin_x86_arch_prctl(current->process->memory, args[0], args[1]);
    case GUEST_EXECVE: return exec_program(current, args);
    case GUEST_CLONE_THREAD: return clone_thread(current, args);
    case GUEST_FORK: return fork_guest(current, args);
    case GUEST_WAIT: return wait_guest(args);
    case GUEST_GETRUSAGE: return resource_usage((int32_t)args[0], args[1]);
    case GUEST_YIELD: return sched_yield() < 0 ? -linux_errno_from_posix(errno) : 0;
    case GUEST_PIPE: return pipe_guest(args[0], args[1]);
    case GUEST_TIMERFD_CREATE: return kernel_timerfd_create(&descriptors, (int)(uint32_t)args[0], (unsigned)args[1]);
    case GUEST_TIMERFD_SET: return kernel_timerfd_settime_guest(&descriptors, &memory, args);
    case GUEST_TIMERFD_GET: return kernel_timerfd_gettime_guest(&descriptors, &memory, args);
    case GUEST_NANOSLEEP: return kernel_nanosleep_guest(current, args[0], args[1]);
    case GUEST_CLOCK_NANOSLEEP: return kernel_clock_nanosleep_guest(current, args, darwin_sample_clock);
    case GUEST_ITIMER: return kernel_itimer_guest(current, args, host_real_itimer);
    case GUEST_FUTEX: {
        const KernelFutexHooks hooks = {.unlock_before_sleep = futex_block, .lock_after_sleep = futex_resume,
                                        .ctx = current};
        return kernel_futex_op_tid(&futexes, &memory, args, &hooks, current->tid);
    }
    case GUEST_SETSID:
        kernel_lock_acquire(current, KSYS_LOCK_SIGNAL);
        if (guest_group == process.pid) return -LINUX_EPERM;
        darwin_signal_mailbox_session(process.pid, process.pid);
        return guest_session = guest_group = process.pid;
    case GUEST_GETSID: case GUEST_GETPGID:
        if (args[0] && (int32_t)args[0] != process.pid) return -LINUX_ESRCH;
        return op == GUEST_GETSID ? guest_session : guest_group;
    case GUEST_GETPID: return kernel_getpid(current);
    case GUEST_GETPPID: return getppid();
    case GUEST_GETTID: return kernel_gettid(current);
    case GUEST_SET_TID_ADDRESS:
        clear_child_tid = args[0];
        return kernel_gettid(current);
    case GUEST_GETRANDOM: return darwin_guest_random(&memory, args);
    case GUEST_CLOCK_GETTIME: case GUEST_CLOCK_GETRES: case GUEST_GETTIMEOFDAY: case GUEST_TIME:
        return linux_clock_operation(&memory, op, args, darwin_sample_clock);
    case GUEST_NANOSLEEP:
        return sleep_guest(current, KERNEL_CLOCK_MONOTONIC, 0, args[0], args[1]);
    case GUEST_CLOCK_NANOSLEEP:
        return sleep_guest(current, (uint32_t)args[0], (uint32_t)args[1], args[2], args[3]);
    default: return darwin_x86_memory_call(&address_space, &descriptors, op, args);
    }
}

static int mmap_noreplace_collision(const uint64_t args[6]) {
    return darwin_x86_mmap_noreplace_collision(&address_space, args);
}

static const GuestHost host = {
    .files = &descriptors, .kernel_files = &files, .operation = operation, .events = &host_events,
    .mmap_noreplace_collision = mmap_noreplace_collision,
};

uintptr_t x86_64_shadow_handle_syscall(X86ThreadState *state, uint64_t next_rip) {
    KernelTask *current = kernel_current;
    active_state = state;
    state->saved_rip = next_rip;
    GuestContext regs;
    x86_shadow_save_context(&regs, state);
    GuestSyscall call = {
        .number = state->saved_rax,
        .args = {state->saved_rdi, state->saved_rsi, state->saved_rdx,
                 state->saved_r10, state->saved_r8, state->saved_r9},
        .regs = &regs,
    };
    GuestSyscallResult result = linux_x86_64_syscall(current, &host, &call);
    if (!result.value && !result.seccomp_blocked &&
        (call.number == 59 || call.number == 105 || call.number == 113 || call.number == 117)) {
        kernel_lock_acquire(current, KSYS_LOCK_SIGNAL);
        darwin_signal_mailbox_update(current);
    }
    if (!result.exited) kernel_syscall_exit(current, call.number, result.value);
    if (result.exited) {
        if (result.exited == GUEST_EXIT_THREAD) {
            kernel_lock_acquire(current, KSYS_LOCK_ALL);
            end_guest_thread(current);
            int remaining_threads = process.tasks != NULL;
            kernel_lock_release(current);
            if (remaining_threads) {
                x86_shadow_thread_exit(state);
                siglongjmp(*guest_exit, 1);
            }
        }
        _exit((int)result.value);
    }
    kernel_lock_release(current);
    current->regs = NULL;
    if (exec_entry.value) {
        x86_shadow_thread_exit(state);
        x86_shadow_thread_init(state, state->dispatch_sp, exec_entry.value, exec_stack.value);
        exec_entry.value = 0;
        return x86_shadow_continue(state);
    }
    x86_shadow_load_context(state, &regs);
    return x86_shadow_continue(state);
}

static const char *init_files(const char *root_path, int writable) {
    process.pid = task.tid = getpid();
    main_thread = pthread_self();
    guest_group = getpgrp();
    guest_session = getsid(0);
    process.host = &darwin_x86_signal_host;
    kernel_locks_init(&process.locks, KERNEL_LOCKS_FINE);
    kernel_futex_init(&futexes);
    kernel_task_link(&task);
    signal(SIGPIPE, SIG_IGN);
    kernel_current = &task;
    if (kernel_identity_setup(getenv("ELFRUN_USER"), getenv("ELFRUN_ALLOW_SETUID")))
        return "invalid Linux identity";
    kernel_cred_start(&task);
    if (darwin_signal_mailbox_init() || darwin_signal_mailbox_start(&task, guest_session))
        return "cannot initialize cross-process Linux signals";
    guest_fd_table_init(&descriptors);
    host_events_init(&descriptors, &kernel_block_hooks);
    kernel_files_init(&files, &descriptors, GUEST_X86_64, &kernel_block_hooks);
    unsigned mount_flags = KERNEL_MOUNT_NODEV | KERNEL_MOUNT_NOSUID;
    if (!writable) mount_flags |= KERNEL_MOUNT_READ_ONLY;
    if (root_path && *root_path &&
        (dir_fs_init(&root, root_path, &kernel_block_hooks) ||
         !kernel_files_mount(&files, "/", &dir_fs_ops, &root, dir_fs_root(&root), mount_flags)))
        return "cannot mount the Linux root directory";
    unsigned builtins = KERNEL_BUILTIN_PROC | KERNEL_BUILTIN_DEV | KERNEL_BUILTIN_SYS;
    if (root_path && *root_path) builtins |= KERNEL_BUILTIN_DEFAULT_HOSTS;
    kernel_builtin_init(&builtin, GUEST_X86_64, builtins,
                        &memory, &descriptors, random_bytes, process_id, parent_id);
    builtin.proc.local_cpu_times = proc_cpu_times;
    if (kernel_builtin_mount(&builtin, &files)) return "cannot mount the kernel file systems";
    for (int fd = STDIN_FILENO; fd <= STDERR_FILENO; ++fd) {
        int copy = fcntl(fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
        if (copy < 0 && errno == EBADF) continue;
        GuestFdResource resource;
        if (copy < 0 || host_file_open(copy, NULL, &kernel_block_hooks, &resource) ||
            guest_fd_install(&descriptors, fd, resource, 0) < 0)
            return "cannot initialize Linux standard streams";
    }
    return NULL;
}

static const char *run_image(KernelProgram *program, int embedded) {
    X86InsnPolicy policy;
    const char *error = x86_shadow_configure(getenv("ELFRUN_INSN_POLICY"), getenv("ELFRUN_CPU"), &policy, &model);
    if (error) return error;
    if (kernel_signal_set_cpu(&process, &model)) return "cannot configure Linux x86-64 signal frames";
    memory.page_size = guest_abi_x86_64.page_size;
    if ((size_t)getpagesize() != memory.page_size) return "Darwin x86_64 must provide 4 KiB pages";
    if (darwin_x86_memory_init(&address_space, &memory)) return "cannot reserve the Darwin guest address space";
    GuestAddress entry, stack;
    error = darwin_x86_program_load(&address_space, program, &model, &entry, &stack);
    if (error) return error;
    kernel_program_show(&builtin, program);
    if (embedded) program->exec = (KernelExec){0};
    kernel_program_release(program);
    linux_trace_set_mask(linux_trace_parse_env(getenv("ELFRUN_TRACE")));
    if ((error = darwin_x86_shadow_init(&memory, &policy))) return error;
    sigjmp_buf exit;
    guest_exit = &exit;
    if (sigsetjmp(exit, 0)) pthread_exit(NULL);
    return darwin_x86_shadow_enter(entry.value, stack.value);
}

int main(int argc, char **argv) {
    int embedded = argc == 1 || !strcmp(argv[1], "embedded");
    const char *root_path = getenv("ELFRUN_ROOT");
    const char *volume_path = NULL, *volume_guest = NULL;
    int volume_read_only = 0;
    int guest_path = 0, writable = 0;
    if (!embedded) {
        if (argc < 3 || strcmp(argv[1], "run")) goto usage;
        int index = 2;
        if (!strcmp(argv[index], "--bind-ro") || !strcmp(argv[index], "--bind-rw")) {
            if (argc < 8 || !argv[index + 1][0] || argv[index + 2][0] != '/' || !strcmp(argv[index + 2], "/"))
                goto usage;
            volume_path = argv[index + 1];
            volume_guest = argv[index + 2];
            volume_read_only = !strcmp(argv[index], "--bind-ro");
            index += 3;
        }
        if (!strcmp(argv[index], "--rootfs") || !strcmp(argv[index], "--rootfs-rw")) {
            if (argc < index + 3 || !argv[index + 1][0] || argv[index + 2][0] != '/') goto usage;
            root_path = argv[index + 1];
            guest_path = 1;
            writable = !strcmp(argv[index], "--rootfs-rw");
            index += 2;
        }
        argc -= index;
        argv += index;
    }
    const char *failure = init_files(root_path, writable);
    if (failure) goto failed;
    if (volume_path) {
        unsigned flags = KERNEL_MOUNT_NODEV | KERNEL_MOUNT_NOSUID;
        if (volume_read_only) flags |= KERNEL_MOUNT_READ_ONLY;
        if (dir_fs_init(&volume, volume_path, &kernel_block_hooks) ||
            !kernel_files_mount(&files, volume_guest, &dir_fs_ops, &volume, dir_fs_root(&volume), flags)) {
            failure = "cannot bind the Linux volume";
            goto failed;
        }
    }
    KernelProgram program = {0};
    size_t envc = 0;
    while (environ[envc]) ++envc;
    int error = 0;
    if (embedded) {
        char *name = argv[0];
        if (argc > 1) {
            --argc;
            ++argv;
            argv[0] = name;
        }
        unsigned long section_size;
        const unsigned char *bytes = getsectiondata(&_mh_execute_header, "__DATA_CONST", "__guest_elf", &section_size);
        if (!bytes || !section_size) {
            fputs("elfrun: no embedded ELF. Use elfrun run ELF [ARGS ...]\n", stderr);
            return 2;
        }
        program.exec = (KernelExec){.contents = {.data = bytes, .size = section_size},
                                    .argc = argc, .argv = argv, .envc = envc, .envp = environ};
        snprintf(program.exec.path, sizeof(program.exec.path), "%s", argv[0]);
        snprintf(program.exec.program, sizeof(program.exec.program), "%s", argv[0]);
    } else if (guest_path) {
        error = kernel_exec_open(&files, argv[0], argc, argv, envc, environ, &program.exec);
    } else {
        int fd = open(argv[0], O_RDONLY | O_CLOEXEC | O_NONBLOCK);
        if (fd < 0) {
            error = errno;
            fprintf(stderr, "elfrun: %s: %s\n", argv[0], strerror(error));
            return 126;
        }
        GuestFdResource resource;
        error = host_file_open(fd, NULL, NULL, &resource);
        if (!error) {
            GuestFileDescription *file = guest_file_create(&descriptors, resource);
            error = file ? kernel_exec_file(&files, file, argv[0], argc, argv, envc, environ, &program.exec)
                         : -LINUX_ENOMEM;
        }
    }
    if (!error) error = kernel_program_prepare(&files, GUEST_X86_64, &program);
    if (error) {
        fprintf(stderr, "elfrun: %s: cannot prepare Linux executable (errno %d)\n", argv[0], -error);
        return 126;
    }
    failure = run_image(&program, embedded);
failed:
    fprintf(stderr, "elfrun: %s: %s\n", argv[0], failure);
    return 126;
usage:
    fputs("usage: elfrun run [--bind-ro HOST GUEST | --bind-rw HOST GUEST] "
          "[--rootfs ROOT | --rootfs-rw ROOT] ELF [ARGS ...] | elfrun embedded [ARGS ...]\n", stderr);
    return 2;
}

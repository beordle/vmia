#include "darwin_guest.h"
#include "../core/dns.h"
#include "../perf/darwin/perf.h"
#include "fd_events.h"
#include "fixed_native.h"
#include "guest_code.h"
#include "guest_futex.h"
#include "guest_jit.h"
#include "instance_jobs.h"
#include "process.h"
#include "rootfs.h"
#include "session.h"
#include "signal_frame.h"
#include "unix_message.h"
#include "../core/abi_wire.h"
#include "../core/errno_map.h"
#include "../core/file_io.h"
#include "../core/mm.h"
#include "../core/pipe.h"
#include "../core/signal.h"
#include "../core/socket.h"
#include "../core/sysvipc.h"
#include "../core/vfs.h"

#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <signal.h>
#include <stdatomic.h>
#include <sys/file.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <sys/xattr.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum {
    LINUX_AT_FDCWD = KERNEL_AT_FDCWD,
    LINUX_AT_SYMLINK_NOFOLLOW = KERNEL_AT_SYMLINK_NOFOLLOW,
    LINUX_AT_EMPTY_PATH = KERNEL_AT_EMPTY_PATH,
    LINUX_AT_REMOVEDIR = KERNEL_AT_REMOVEDIR,
    LINUX_AT_EACCESS = KERNEL_AT_EACCESS,
    LINUX_O_CREAT = KOPEN_CREAT, LINUX_O_EXCL = KOPEN_EXCL, LINUX_O_NOCTTY = KOPEN_NOCTTY,
    LINUX_O_TRUNC = KOPEN_TRUNC, LINUX_O_APPEND = KOPEN_APPEND, LINUX_O_NONBLOCK = KOPEN_NONBLOCK,
    LINUX_O_DIRECTORY = KOPEN_DIRECTORY, LINUX_O_NOFOLLOW = KOPEN_NOFOLLOW,
    LINUX_O_DIRECT = KOPEN_DIRECT, LINUX_O_LARGEFILE = KOPEN_LARGEFILE,
    LINUX_O_CLOEXEC = KOPEN_CLOEXEC, LINUX_O_PATH = KOPEN_PATH,
    LINUX_MAP_PRIVATE_ANONYMOUS = 0x22, LINUX_MAP_NORESERVE = 0x4000, LINUX_MAP_STACK = 0x20000,
};

typedef struct {
    int mount;
    int listing;
    unsigned path_flags;
    unsigned link_length;
    char link_target[];
} GuestVfsFile;

static struct {
    GuestMemory *memory;
    GuestFdTable files;
    int rootfs;
    int broker;
    int in_instance;
    int trace_file_io;
    mode_t file_mask;
    uint64_t brk;
    uint64_t proc_virtual_bytes;
    uint64_t proc_version;
    int proc_publish_active;
    RootfsHandle cwd, executable;
    char virtual_cwd[ROOTFS_PATH_MAX];
    uint64_t image_base;
    size_t image_size;
    DarwinGuestExec exec;
    pthread_mutex_t *lock;
    LinuxSigAction signals[65];
    uint64_t rlimits[16][2];
    uint64_t cap_effective, cap_permitted, cap_inheritable;
    pid_t initial_pid;
} task;
static _Thread_local uint64_t signal_mask;
static KernelSignalState sigstate;
static _Atomic uint64_t host_pending_mask;
static _Atomic int32_t host_pending_pid[64];
static GuestSockets sockets;
static KernelVfs vfs;

static uint64_t file_io_start(void) {
    return task.trace_file_io ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
}

static void trace_file_io(const char *operation, uint64_t start) {
    if (!start) return;
    uint64_t end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (end - start < 5000000) return;
    uint64_t thread = 0;
    pthread_threadid_np(NULL, &thread);
    dprintf(STDERR_FILENO, "elfrun file_io op=%s pid=%d thread=%llu start_us=%llu elapsed_us=%llu\n",
            operation, getpid(), thread, start / 1000, (end - start) / 1000);
}

int darwin_linux_to_darwin_sig(int lsig) {
    if (lsig <= 0 || lsig > 31) return 0;
    switch (lsig) {
    case 7:  return SIGBUS;    // Linux SIGBUS(7) -> Darwin 10
    case 10: return SIGUSR1;   // Linux SIGUSR1(10) -> Darwin 30
    case 12: return SIGUSR2;   // Linux SIGUSR2(12) -> Darwin 31
    case 17: return SIGCHLD;   // Linux SIGCHLD(17) -> Darwin 20
    case 18: return SIGCONT;   // Linux SIGCONT(18) -> Darwin 19
    case 19: return SIGSTOP;   // Linux SIGSTOP(19) -> Darwin 17
    case 20: return SIGTSTP;   // Linux SIGTSTP(20) -> Darwin 18
    case 21: return SIGTTIN;   // 21
    case 22: return SIGTTOU;   // 22
    case 23: return SIGURG;    // Linux SIGURG(23) -> Darwin 16
    case 24: return SIGXCPU;   // 24
    case 25: return SIGXFSZ;   // 25
    case 26: return SIGVTALRM; // 26
    case 27: return SIGPROF;   // 27
    case 28: return SIGWINCH;  // 28
    case 29: return SIGIO;     // Linux SIGIO(29) -> Darwin 23
    case 31: return SIGSYS;    // Linux SIGSYS(31) -> Darwin 12
    default: return lsig;      // 1..6, 8, 9, 11, 13, 14, 15 match identically
    }
}

int darwin_darwin_to_linux_sig(int dsig) {
    if (dsig <= 0 || dsig > 31) return dsig;
    switch (dsig) {
    case SIGBUS:    return 7;
    case SIGSYS:    return 31;
    case SIGURG:    return 23;
    case SIGSTOP:   return 19;
    case SIGTSTP:   return 20;
    case SIGCONT:   return 18;
    case SIGCHLD:   return 17;
    case SIGIO:     return 29;
    case SIGUSR1:   return 10;
    case SIGUSR2:   return 12;
    default:        return dsig;
    }
}

void darwin_guest_record_host_signal(int lsig, int32_t sender_pid) {
    if (lsig < 1 || lsig > 64) return;
    unsigned idx = (unsigned)(lsig - 1);
    atomic_store_explicit(&host_pending_pid[idx], sender_pid, memory_order_relaxed);
    atomic_fetch_or_explicit(&host_pending_mask, UINT64_C(1) << idx, memory_order_release);
}

void darwin_guest_drain_host_signals(void) {
    uint64_t bits = atomic_exchange_explicit(&host_pending_mask, 0, memory_order_acq_rel);
    while (bits) {
        unsigned idx = (unsigned)__builtin_ctzll(bits);
        bits &= bits - 1;
        int lsig = (int)(idx + 1);
        int32_t spid = atomic_load_explicit(&host_pending_pid[idx], memory_order_relaxed);
        kernel_signal_queue(&sigstate, lsig, (uint32_t)(spid > 0 ? spid : getpid()),
                            guest_effective_uid(), LINUX_SI_USER);
    }
}

static int darwin_vfs_random(void *buf, size_t len) {
    arc4random_buf(buf, len);
    return 0;
}

static int64_t darwin_vfs_pid(void) { return (int64_t)darwin_session_pid(); }
static int64_t darwin_vfs_ppid(void) {
    if (darwin_session) return darwin_session_parent();
    return getpid() == task.initial_pid ? 1 : (int64_t)getppid();
}

static int darwin_vfs_describe_fd(GuestFdResource res, char *out, size_t cap);
static int darwin_proc_summary(KernelProcSummary *summary, int32_t **pids);
static int darwin_proc_task(int32_t pid, KernelProcTask *process);
static void unlock_for_io(void) {
    guest_code_host_block();
    perf_process_unlock(task.lock);
}
static void relock_after_io(void) {
    perf_process_lock(task.lock);
    guest_code_host_unblock();
}
static void darwin_block_unlock(void *ctx) {
    (void)ctx;
    unlock_for_io();
}
static void darwin_block_lock(void *ctx) {
    (void)ctx;
    relock_after_io();
}
static const KernelBlockHooks darwin_io_hooks = {
    .unlock_before_sleep = darwin_block_unlock,
    .lock_after_sleep = darwin_block_lock,
    .ctx = NULL,
};
GuestFdTable *darwin_guest_session_files(void) { return &task.files; }
int darwin_guest_session_import_socket(int native, int slot, unsigned flags, unsigned status) {
    unsigned options = status | (flags & GUEST_FD_CLOEXEC ? GUEST_EVENT_CLOEXEC : 0);
    int temporary = guest_socket_import(&sockets, (uintptr_t)native, options);
    if (temporary < 0 || temporary == slot) return temporary;
    int result = guest_fd_install_description(&task.files, slot, guest_fd_file(&task.files, temporary), flags);
    guest_fd_close(&task.files, temporary);
    return result;
}
const KernelBlockHooks *darwin_guest_session_hooks(void) { return &darwin_io_hooks; }

const GuestFileDescription *darwin_guest_session_description(uint64_t id) {
    for (int i = 0; i < GUEST_FD_LIMIT; ++i) {
        const GuestFileDescription *file = guest_fd_file(&task.files, i);
        if (file && guest_file_id(file) == id) return file;
    }
    return NULL;
}

static int local_socket_path(enum GuestLocalOperation op, int socket, const char *path, char *name);

int darwin_linux_errno(int error) {
    return linux_errno_from_posix(error);
}

static void close_native_file(GuestFdResource resource) {
    close((int)resource.handle);
    if (resource.kind == GUEST_FILE_DIRECTORY) {
        GuestVfsFile *file = resource.metadata;
        if (file->listing >= 0) close(file->listing);
    }
    free(resource.metadata);
}

GuestFdResource darwin_native_file(int fd) {
    return (GuestFdResource){.handle = (uintptr_t)fd, .close = close_native_file};
}

GuestFdResource darwin_stream_file(int fd) {
    GuestFdResource resource = darwin_native_file(fd);
    resource.kind = GUEST_FILE_STREAM;
    return resource;
}

int darwin_guest_process_lock_init(pthread_mutex_t *lock) {
    pthread_mutexattr_t attributes;
    int error = pthread_mutexattr_init(&attributes);
    if (error) return error;
    // Short translation and syscall sections share this lock. Allow a running
    // thread to acquire a free lock while a woken waiter is being scheduled.
    error = pthread_mutexattr_setpolicy_np(&attributes, PTHREAD_MUTEX_POLICY_FIRSTFIT_NP);
    if (!error) error = pthread_mutex_init(lock, &attributes);
    pthread_mutexattr_destroy(&attributes);
    return error;
}

static int64_t darwin_vfs_reopen_fd(GuestFdResource resource, int dir_required, uint64_t flags);

int darwin_guest_init(GuestMemory *memory, int rootfs, int broker, int in_instance, DarwinGuestExec exec,
                      pthread_mutex_t *process_lock) {
    task.memory = memory;
    task.rootfs = rootfs;
    task.broker = broker;
    task.in_instance = in_instance;
    const char *trace_io = getenv(WORKER_TRACE_FILE_IO_ENV);
    task.trace_file_io = trace_io && !strcmp(trace_io, "1");
    task.file_mask = 022;
    task.exec = exec;
    task.lock = process_lock;
    task.initial_pid = getpid();
    task.cwd = ROOTFS_ROOT;
    task.executable = ROOTFS_ROOT;
    for (size_t i = 0; i < 16; ++i)
        task.rlimits[i][0] = task.rlimits[i][1] = UINT64_MAX;
    task.rlimits[3][0] = memory->stack.size;
    task.rlimits[7][0] = task.rlimits[7][1] = GUEST_FD_LIMIT;
    uint64_t init_caps = guest_effective_uid() == 0u ? UINT64_C(0x1ffffffffff) : 0u;
    task.cap_effective = init_caps;
    task.cap_permitted = init_caps;
    task.cap_inheritable = 0u;
    guest_fd_table_init(&task.files);
    kernel_signal_state_init(&sigstate);
    sockets = (GuestSockets){.memory = memory, .files = &task.files, .unlock = unlock_for_io, .lock = relock_after_io,
                             .local_path = in_instance ? local_socket_path : NULL};
    kernel_vfs_init(&vfs, GUEST_AARCH64,
                    KERNEL_VFS_MOUNT_PROC | KERNEL_VFS_MOUNT_DEV | KERNEL_VFS_MOUNT_SYS,
                    memory, &task.files, darwin_vfs_random, darwin_vfs_pid, darwin_vfs_ppid);
    vfs.describe_host_fd = darwin_vfs_describe_fd;
    if (vmia_dns_port()) {
        vfs.strict_dns = 1;
        vfs.resolv_conf = VMIA_DNS_RESOLV_CONF;
    }
    vfs.reopen_host_fd = darwin_vfs_reopen_fd;
    if (in_instance) {
        vfs.proc_summary = darwin_proc_summary;
        vfs.proc_task = darwin_proc_task;
    }
    darwin_fd_events_init(&task.files, memory, process_lock);
    for (int fd = 0; fd < 3; ++fd) {
        if (fcntl(fd, F_GETFD) < 0) continue;
        GuestFdResource resource = darwin_stream_file(fd);
        if (in_instance && isatty(fd) && darwin_import_character_file(fd, &resource)) return -1;
        if (guest_fd_install(&task.files, fd, resource, 0) < 0) return -1;
    }
    return 0;
}

static int describe_path(RootfsHandle object, RootfsReply *reply);

static void install_executable(RootfsHandle executable) {
    if (task.executable.fd >= 0) close(task.executable.fd);
    task.executable = executable;
    if (executable.fd >= 0) {
        RootfsReply rep;
        if (describe_path(executable, &rep) == 0 && rep.path[0])
            kernel_vfs_set_process_info(&vfs, rep.path, 0, NULL);
    }
}

int darwin_guest_set_executable(int fd, int mount) {
    int reference = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (reference < 0) return errno;
    install_executable((RootfsHandle){reference, mount});
    return 0;
}

void darwin_guest_image(uint64_t base, size_t size, uint64_t brk) {
    task.brk = brk;
    task.image_base = base;
    task.image_size = size;
}

int darwin_guest_checkpoint_state(DarwinCheckpointState *state) {
    if ((!darwin_session && (task.rootfs >= 0 || task.in_instance)) || task.virtual_cwd[0] ||
        darwin_guest_pending_signals()) return ENOTSUP;
    for (int number = 1; number <= 64; ++number) {
        LinuxSigAction action = task.signals[number];
        if (action.handler || action.flags || action.restorer || action.mask) return ENOTSUP;
    }
    if (!darwin_session) {
        if (task.files.used_bitmap[0] & ~UINT64_C(7)) return ENOTSUP;
        for (size_t word = 1; word < GUEST_FD_BITMAP_WORDS; ++word)
            if (task.files.used_bitmap[word]) return ENOTSUP;
        for (int fd = 0; fd < 3; ++fd) {
            const GuestFdResource *file = guest_fd_get(&task.files, fd);
            if (file && (file->kind != GUEST_FILE_STREAM || file->handle != (uintptr_t)fd ||
                         guest_fd_get_flags(&task.files, fd))) return ENOTSUP;
        }
    }
    state->stdio_mask = (uint32_t)(task.files.used_bitmap[0] & 7);
    state->image_base = task.image_base;
    state->image_size = task.image_size;
    state->brk = task.brk;
    state->umask = task.file_mask;
    state->cmdline_len = (uint32_t)vfs.cmdline_len;
    memcpy(state->cmdline, vfs.cmdline, vfs.cmdline_len);
    strcpy(state->exe_path, vfs.exe_path);
    memcpy(state->rlimits, task.rlimits, sizeof(state->rlimits));
    return 0;
}

int darwin_guest_restore_checkpoint_state(const DarwinCheckpointState *state) {
    if (state->stdio_mask != (task.files.used_bitmap[0] & 7)) return EINVAL;
    task.file_mask = (mode_t)state->umask;
    vfs.cmdline_len = state->cmdline_len;
    memcpy(vfs.cmdline, state->cmdline, vfs.cmdline_len);
    strcpy(vfs.exe_path, state->exe_path);
    memcpy(task.rlimits, state->rlimits, sizeof(task.rlimits));
    darwin_guest_image(state->image_base, state->image_size, state->brk);
    return 0;
}

static int64_t job_call(JobRequest request, int argument, int *output) {
    JobReply reply;
    int file;
    int error = instance_job_call(task.rootfs, request, argument, &reply, &file);
    if (output) *output = file;
    else if (file >= 0) close(file);
    return error ? -darwin_linux_errno(error) : reply.value;
}

static int darwin_proc_summary(KernelProcSummary *summary, int32_t **pids) {
    JobRequest request = {.operation = JOB_PROC_SUMMARY, .argument = pids != NULL};
    JobReply reply;
    int file = -1;
    int error = instance_job_call(task.rootfs, request, -1, &reply, &file);
    if (error) return -darwin_linux_errno(error);
    *summary = reply.summary;
    if (pids) *pids = NULL;
    if (!pids || !summary->processes) {
        if (file >= 0) close(file);
        return 0;
    }
    if (file < 0) return -LINUX_EIO;
    size_t size = (size_t)summary->processes * sizeof(**pids);
    int32_t *list = malloc(size);
    if (!list) { close(file); return -LINUX_ENOMEM; }
    size_t done = 0;
    while (done < size) {
        ssize_t bytes = pread(file, (char *)list + done, size - done, (off_t)done);
        if (bytes < 0 && errno == EINTR) continue;
        if (bytes <= 0) { error = bytes ? errno : EIO; break; }
        done += (size_t)bytes;
    }
    close(file);
    if (error) { free(list); return -darwin_linux_errno(error); }
    *pids = list;
    return 0;
}

static int darwin_proc_task(int32_t pid, KernelProcTask *process) {
    JobRequest request = {.operation = JOB_PROC_TASK, .target = pid};
    JobReply reply;
    int file = -1;
    int error = instance_job_call(task.rootfs, request, -1, &reply, &file);
    if (file >= 0) close(file);
    if (error) return -darwin_linux_errno(error);
    *process = reply.task;
    return 0;
}

static JobRequest proc_identity_request(uint64_t virtual_bytes) {
    JobRequest request = {.operation = JOB_PROC_IDENTITY, .proc_version = ++task.proc_version};
    kernel_vfs_proc_identity(&vfs, virtual_bytes, &request.identity);
    return request;
}

void darwin_guest_set_proc_identity(size_t argc, char *const argv[]) {
    kernel_vfs_set_process_info(&vfs, NULL, argc, argv);
    if (!task.in_instance) return;
    uint64_t bytes = mm_mapped_bytes(task.memory);
    if (job_call(proc_identity_request(bytes), -1, NULL) == 0) task.proc_virtual_bytes = bytes;
}

void darwin_guest_proc_memory_changed(void) {
    if (!task.in_instance || task.proc_publish_active) return;
    uint64_t bytes = mm_mapped_bytes(task.memory);
    if (bytes == task.proc_virtual_bytes) return;

    // One publisher per process. Concurrent mapping changes are picked up from
    // the latest map after the round trip, without a separate IPC for each one.
    task.proc_publish_active = 1;
    do {
        JobRequest request = proc_identity_request(bytes);
        unlock_for_io();
        int64_t result = job_call(request, -1, NULL);
        relock_after_io();
        if (result < 0) break;
        // An exec may have published a newer identity while we were unlocked.
        if (request.proc_version == task.proc_version) task.proc_virtual_bytes = bytes;
        bytes = mm_mapped_bytes(task.memory);
    } while (bytes != task.proc_virtual_bytes);
    task.proc_publish_active = 0;
}

void darwin_guest_on_exec(void) {
    if (task.in_instance) job_call((JobRequest){.operation = JOB_EXEC}, -1, NULL);
    guest_fd_close_on_exec(&task.files);
    kernel_sysvipc_on_exec();
    atomic_store_explicit(&host_pending_mask, 0, memory_order_release);
    kernel_signal_clear_all(&sigstate);
    darwin_signal_reset_cookies();
    for (size_t index = 0; index < sizeof(task.signals) / sizeof(task.signals[0]); ++index)
        if (task.signals[index].handler != 1) task.signals[index] = (LinuxSigAction){0};
}

static int64_t stream_transfer(const void *context, GuestFdResource resource, void *buffer, size_t count, int writing) {
    (void)context;
    int fd = (int)resource.handle;
    guest_code_host_block();
    perf_process_unlock(task.lock);
    ssize_t result = writing ? write(fd, buffer, count) : read(fd, buffer, count);
    int error = errno;
    perf_process_lock(task.lock);
    guest_code_host_unblock();
    if (result < 0 && writing && error == EPIPE && task.signals[13].handler == 0) {
        // Default SIGPIPE disposition in Linux terminates the process.
        raise(SIGPIPE);
    }
    return result < 0 ? -darwin_linux_errno(error) : result;
}

static unsigned path_flags(GuestFdResource resource) {
    const GuestVfsFile *file = resource.metadata;
    return file && (resource.kind == GUEST_FILE_NATIVE || resource.kind == GUEST_FILE_DIRECTORY)
        ? file->path_flags : 0;
}

int darwin_path_only(GuestFdResource resource) {
    return path_flags(resource) != 0;
}

enum {
    MEMFD_SEAL_SLOTS   = 64,
    LINUX_F_ADD_SEALS  = 1033,
    LINUX_F_GET_SEALS  = 1034,
    LINUX_F_SEAL_SEAL   = 1,
    LINUX_F_SEAL_SHRINK = 2,
    LINUX_F_SEAL_GROW   = 4,
    LINUX_F_SEAL_WRITE  = 8,
    LINUX_F_SEAL_FUTURE_WRITE = 16,
    LINUX_F_SEAL_EXEC   = 32,
};
static int memfd_get_seals(int nfd, uint32_t *seals_out, char *name_out, size_t name_cap);

static int64_t rw(GuestFdResource resource, GuestAddress address, size_t count, int writing) {
    int end;
    if (darwin_session_is_pipe(resource, &end)) {
        if (writing != end) return -LINUX_EBADF;
        for (int slot = 0; slot < GUEST_FD_LIMIT; ++slot) {
            GuestFileDescription *file = guest_fd_file(&task.files, slot);
            if (file && guest_file_resource(file)->handle == resource.handle)
                return darwin_session_pipe_io((int)resource.handle, guest_memory_data(task.memory, address.value),
                    count, writing, address.value, guest_file_id(file), &darwin_io_hooks);
        }
        return -LINUX_EBADF;
    }
    if (resource.kind == GUEST_FILE_KERNEL) {
        void *data = guest_memory_data(task.memory, address.value);
        return writing ? kernel_file_write(resource, data, count, &darwin_io_hooks)
                       : kernel_file_read(resource, data, count, &darwin_io_hooks);
    }
    if (guest_socket_resource(resource)) return guest_socket_rw(&sockets, resource, address, count, writing);
    if (darwin_event_resource(resource)) return darwin_event_io(resource, address, count, writing);
    if (darwin_path_only(resource)) return -9;
    if (!count) return 0;
    if (resource.kind == GUEST_FILE_DIRECTORY) return -21;
    void *data = guest_memory_data(task.memory, address.value);
    int fd = (int)resource.handle;
    if (writing && guest_jit_backing_fd(fd)) return -9;
    if (writing && resource.kind == GUEST_FILE_NATIVE) {
        uint32_t seals = 0;
        if (memfd_get_seals(fd, &seals, NULL, 0) == 0) {
            if (seals & 8u) return -LINUX_EPERM; // F_SEAL_WRITE
            if (seals & 4u) { // F_SEAL_GROW
                struct stat st;
                off_t cur = lseek(fd, 0, SEEK_CUR);
                if (fstat(fd, &st) == 0 && cur >= 0 && cur + (off_t)count > st.st_size)
                    return -LINUX_EPERM;
            }
        }
    }
    if (resource.kind == GUEST_FILE_STREAM || resource.kind == GUEST_FILE_PTY_MASTER ||
        resource.kind == GUEST_FILE_PTY_SLAVE)
        return guest_stream_rw(task.memory, resource, address, count, writing, stream_transfer, NULL);
    ssize_t result = writing ? write(fd, data, count) : read(fd, data, count);
    return result < 0 ? -darwin_linux_errno(errno) : result;
}

static int64_t io_vectors(GuestFdResource resource, const GuestIOVec *vectors, size_t count, int writing) {
    if (resource.kind == GUEST_FILE_KERNEL) {
        int64_t total = 0;
        for (size_t i = 0; i < count; ++i) {
            if (!vectors[i].length) continue;
            void *data = guest_memory_data(task.memory, vectors[i].base.value);
            int64_t n = writing ? kernel_file_write(resource, data, (size_t)vectors[i].length, NULL)
                                : kernel_file_read(resource, data, (size_t)vectors[i].length, NULL);
            if (n < 0) return total ? total : n;
            total += n;
            if ((uint64_t)n < vectors[i].length) break;
        }
        return total;
    }
    if (guest_socket_resource(resource)) return writing ? guest_socket_writev(&sockets, resource, vectors, count)
                                                       : guest_socket_readv(&sockets, resource, vectors, count);
    if (darwin_event_resource(resource)) return -22;
    if (darwin_path_only(resource)) return -9;
    if (resource.kind == GUEST_FILE_DIRECTORY) return -21;
    if (writing && guest_jit_backing_fd((int)resource.handle)) return -9;
    if (resource.kind == GUEST_FILE_STREAM || resource.kind == GUEST_FILE_PTY_MASTER ||
        resource.kind == GUEST_FILE_PTY_SLAVE)
        return writing ? guest_stream_writev(task.memory, resource, vectors, count, stream_transfer, NULL)
                       : guest_stream_readv(task.memory, resource, vectors, count, stream_transfer, NULL);
    struct iovec native[1024];
    for (size_t index = 0; index < count; ++index)
        native[index] = (struct iovec){guest_memory_data(task.memory, vectors[index].base.value),
                                      (size_t)vectors[index].length};
    int fd = (int)resource.handle;
    ssize_t result = writing ? writev(fd, native, (int)count) : readv(fd, native, (int)count);
    return result < 0 ? -darwin_linux_errno(errno) : result;
}

static int64_t write_vectors(GuestFdResource resource, const GuestIOVec *vectors, size_t count) {
    return io_vectors(resource, vectors, count, 1);
}

static int64_t read_vectors(GuestFdResource resource, const GuestIOVec *vectors, size_t count) {
    return io_vectors(resource, vectors, count, 0);
}

typedef struct {
    RootfsHandle start;
    char name[ROOTFS_PATH_MAX];
} GuestPath;

static RootfsHandle path_handle(const GuestFdResource *resource) {
    return (RootfsHandle){(int)resource->handle, ((const GuestVfsFile *)resource->metadata)->mount};
}

static int path_from_virtual_dir(GuestPath *path, const char *base) {
    char absolute[ROOTFS_PATH_MAX];
    int requires_directory;
    int error = kernel_vfs_normalize(base, path->name, absolute, sizeof(absolute), &requires_directory);
    if (error) return error;
    size_t length = strlen(absolute);
    if (requires_directory && length > 1) {
        if (length + 1 >= sizeof(absolute)) return -LINUX_ENAMETOOLONG;
        absolute[length++] = '/';
    }
    absolute[length] = '\0';
    memcpy(path->name, absolute, length + 1);
    path->start = ROOTFS_ROOT;
    return 0;
}

static int guest_path(int dir, uint64_t address, GuestPath *path) {
    path->start = ROOTFS_ROOT;
    int error = guest_copy_string(task.memory, address, path->name, sizeof(path->name));
    if (error || path->name[0] == '/' || !path->name[0]) return error;
    if (dir == LINUX_AT_FDCWD) {
        if (task.virtual_cwd[0]) return path_from_virtual_dir(path, task.virtual_cwd);
        path->start = task.cwd;
    } else {
        const GuestFdResource *resource = guest_fd_get(&task.files, dir);
        if (!resource) return -9;
        char vbase[128];
        if (kernel_vfs_dir_path(*resource, vbase, sizeof(vbase)) == 0)
            return path_from_virtual_dir(path, vbase);
        if (resource->kind != GUEST_FILE_DIRECTORY) return -20;
        path->start = path_handle(resource);
    }
    return 0;
}

static int describe_path(RootfsHandle object, RootfsReply *reply) {
    if (object.fd < 0) {
        strcpy(reply->path, "/");
        return 0;
    }
    int unused;
    return rootfs_at(task.rootfs, ROOTFS_DESCRIBE, object, "", ROOTFS_ROOT, "", 0, 0, reply, &unused)
        ? -darwin_linux_errno(errno) : 0;
}

int darwin_guest_session_file_path(const GuestFdResource *file, char *path, size_t capacity) {
    if (file->kind != GUEST_FILE_NATIVE || !file->metadata || darwin_path_only(*file)) return ENOTSUP;
    RootfsReply reply;
    int unused;
    if (rootfs_at(task.rootfs, ROOTFS_DESCRIBE, path_handle(file), "", ROOTFS_ROOT, "", 0, 0, &reply, &unused))
        return errno;
    if (reply.path[0] != '/' || strlcpy(path, reply.path, capacity) >= capacity) return ENOTSUP;
    return 0;
}

static int describe_cwd(RootfsReply *reply) {
    if (!task.virtual_cwd[0]) return describe_path(task.cwd, reply);
    strcpy(reply->path, task.virtual_cwd);
    return 0;
}

static int local_socket_path(enum GuestLocalOperation op, int socket, const char *path, char *name) {
    RootfsReply reply;
    if (op == GUEST_LOCAL_NAME) {
        if (rootfs_request_socket(task.rootfs, ROOTFS_SOCKET_NAME, path, -1, &reply)) return errno;
        if (strlen(reply.path) >= GUEST_UNIX_PATH) return ENAMETOOLONG;
        strcpy(name, reply.path);
        return 0;
    }
    char resolved[ROOTFS_PATH_MAX];
    if (path[0] != '/' && path[0] != '@') {
        if (describe_cwd(&reply)) return ENOENT;
        int size = snprintf(resolved, sizeof(resolved), "%s/%s", reply.path, path);
        if (size < 0 || size >= (int)sizeof(resolved)) return ENAMETOOLONG;
        path = resolved;
    }
    enum RootfsQuery query = op == GUEST_LOCAL_BIND ? ROOTFS_SOCKET_BIND : ROOTFS_SOCKET_CONNECT;
    return rootfs_request_socket(task.rootfs, query, path, socket, &reply) ? errno : 0;
}

static int mutate_guest(enum RootfsQuery query, int dir, uint64_t address, mode_t mode,
                        int second_dir, uint64_t second_address) {
    GuestPath path, second = {.start = ROOTFS_ROOT};
    int error = guest_path(dir, address, &path);
    if (error) return error;
    if (query == ROOTFS_RENAME || query == ROOTFS_LINK)
        error = guest_path(second_dir, second_address, &second);
    if (query == ROOTFS_SYMLINK)
        error = guest_copy_string(task.memory, second_address, second.name, sizeof(second.name));
    if (error) return error;
    RootfsReply reply;
    int file;
    return rootfs_at(task.rootfs, query, path.start, path.name, second.start, second.name, 0, mode, &reply, &file)
        ? -darwin_linux_errno(errno) : 0;
}

static int register_opened(GuestFdResource resource, uint64_t guest_flags) {
    int fd = (int)resource.handle;
    int flags = fcntl(fd, F_GETFL);
    if (flags >= 0) {
        int updated = guest_flags & LINUX_O_NONBLOCK ? flags | O_NONBLOCK : flags & ~O_NONBLOCK;
        if (updated == flags || !fcntl(fd, F_SETFL, updated)) {
            unsigned descriptor_flags = guest_flags & LINUX_O_CLOEXEC ? GUEST_FD_CLOEXEC : 0;
            return guest_fd_add(&task.files, resource, descriptor_flags);
        }
    }
    int error = errno;
    resource.close(resource);
    return -darwin_linux_errno(error);
}

typedef struct { uint32_t number; int lifetime; } GuestPty;

static void close_pty_file(GuestFdResource resource) {
    const GuestPty *pty = resource.metadata;
    int lifetime = pty->lifetime;
    close_native_file(resource);
    if (lifetime >= 0) close(lifetime);
}

static int pty_file(int file, uint32_t number, int lifetime, GuestFdResource *resource) {
    GuestPty *pty = malloc(sizeof(*pty));
    if (!pty) return -12;
    *pty = (GuestPty){number, lifetime};
    *resource = (GuestFdResource){
        .handle = (uintptr_t)file, .metadata = pty, .close = close_pty_file,
        .kind = lifetime >= 0 ? GUEST_FILE_PTY_MASTER : GUEST_FILE_PTY_SLAVE,
    };
    return 0;
}

int darwin_import_character_file(int fd, GuestFdResource *resource) {
    if (task.in_instance) {
        int64_t number = job_call((JobRequest){.operation = JOB_TTY_IDENTIFY}, fd, NULL);
        if (number > 0) return pty_file(fd, (uint32_t)number, -1, resource);
    }
    *resource = darwin_stream_file(fd);
    return 0;
}

static int64_t register_pty(int file, uint32_t number, int lifetime, uint64_t flags) {
    GuestFdResource resource;
    int error = pty_file(file, number, lifetime, &resource);
    if (error) {
        close(file);
        if (lifetime >= 0) close(lifetime);
        return error;
    }
    return register_opened(resource, flags);
}

static int64_t open_pty_peer(uint32_t number, uint64_t flags) {
    unsigned access = flags & 3;
    if (access > 2 || (flags & ~(UINT64_C(3) | LINUX_O_NOCTTY | LINUX_O_NONBLOCK |
                                 LINUX_O_LARGEFILE | LINUX_O_CLOEXEC))) return -22;
    int file;
    int64_t result = job_call((JobRequest){.operation = JOB_TTY_PEER, .terminal = number, .argument = access},
                              -1, &file);
    if (result < 0) return result;
    if (file < 0) return -5;
    result = register_pty(file, number, -1, flags);
    if (result >= 0 && access != 1 && !(flags & LINUX_O_NOCTTY))
        job_call((JobRequest){.operation = JOB_TTY_ATTACH, .terminal = number}, -1, NULL);
    return result;
}

static int64_t open_device(const char *path, uint64_t flags) {
    while (*path == '/') ++path;
    if (!strcmp(path, "dev/urandom")) {
        if (flags & ~(LINUX_O_NOCTTY | LINUX_O_NONBLOCK | LINUX_O_LARGEFILE |
                      LINUX_O_CLOEXEC | LINUX_O_NOFOLLOW)) return -13;
        RootfsReply reply;
        int fd;
        if (rootfs_request(task.rootfs, ROOTFS_DEV_URANDOM, "", &reply, &fd))
            return -darwin_linux_errno(errno);
        return fd < 0 ? -5 : register_opened(darwin_native_file(fd), flags);
    }
    if (!task.in_instance) return INT64_MIN;
    if (!strcmp(path, "dev/null")) {
        unsigned access = flags & 3;
        if (access > 2 || (flags & ~(UINT64_C(3) | LINUX_O_NOCTTY | LINUX_O_NONBLOCK |
                                     LINUX_O_LARGEFILE | LINUX_O_CLOEXEC | LINUX_O_CREAT |
                                     LINUX_O_EXCL | LINUX_O_TRUNC | LINUX_O_APPEND | LINUX_O_NOFOLLOW))) return -22;
        if ((flags & (LINUX_O_CREAT | LINUX_O_EXCL)) == (LINUX_O_CREAT | LINUX_O_EXCL)) return -17;
        char mode[] = {(char)('0' + access), 0};
        RootfsReply reply;
        int fd;
        if (rootfs_request(task.rootfs, ROOTFS_DEV_NULL, mode, &reply, &fd))
            return -darwin_linux_errno(errno);
        return fd < 0 ? -5 : register_opened(darwin_native_file(fd), flags);
    }
    if (!strcmp(path, "dev/tty")) {
        if ((flags & (LINUX_O_CREAT | LINUX_O_EXCL)) == (LINUX_O_CREAT | LINUX_O_EXCL)) return -LINUX_EEXIST;
        flags &= ~(LINUX_O_CREAT | LINUX_O_EXCL | LINUX_O_TRUNC | LINUX_O_NOFOLLOW);
        int64_t number = job_call((JobRequest){.operation = JOB_TTY_CURRENT}, -1, NULL);
        return number < 0 ? number : open_pty_peer((uint32_t)number, flags | LINUX_O_NOCTTY);
    }
    if (!strcmp(path, "dev/ptmx") || !strcmp(path, "dev/pts/ptmx")) {
        if ((flags & 3) != 2 || (flags & ~(UINT64_C(3) | LINUX_O_NOCTTY | LINUX_O_NONBLOCK |
                                           LINUX_O_LARGEFILE | LINUX_O_CLOEXEC))) return -22;
        int lifetime[2];
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, lifetime)) return -darwin_linux_errno(errno);
        int file;
        int64_t number = job_call((JobRequest){.operation = JOB_TTY_OPEN}, lifetime[0], &file);
        close(lifetime[0]);
        if (number < 0 || file < 0) {
            close(lifetime[1]);
            return number < 0 ? number : -5;
        }
        return register_pty(file, (uint32_t)number, lifetime[1], flags);
    }
    if (strncmp(path, "dev/pts/", 8)) return INT64_MIN;
    path += 8;
    size_t digits = strspn(path, "0123456789");
    if (!digits || path[digits] || digits > 10 || (*path == '0' && digits > 1)) return -2;
    unsigned long number = strtoul(path, NULL, 10);
    if (number > INT32_MAX) return -2;
    return open_pty_peer((uint32_t)number, flags);
}

static int64_t open_path_device(const GuestPath *path, uint64_t flags) {
    if (path->name[0] == '/' || path->start.fd < 0) return open_device(path->name, flags);
    const char *leaf = strrchr(path->name, '/');
    leaf = leaf ? leaf + 1 : path->name;
    if (!task.in_instance && strcmp(leaf, "urandom")) return INT64_MIN;
    if (!*leaf || (strcmp(leaf, "null") && strcmp(leaf, "urandom") && strcmp(leaf, "tty") && strcmp(leaf, "ptmx") &&
                   leaf[strspn(leaf, "0123456789")])) return INT64_MIN;
    RootfsReply cwd;
    if (describe_path(path->start, &cwd)) return INT64_MIN;
    char absolute[ROOTFS_PATH_MAX];
    int size = snprintf(absolute, sizeof(absolute), "%s%s%s", cwd.path, strcmp(cwd.path, "/") ? "/" : "", path->name);
    if (size < 0 || size >= (int)sizeof(absolute)) return -36;
    return open_device(absolute, flags);
}

static int darwin_vfs_describe_fd(GuestFdResource res, char *out, size_t cap) {
    if (res.kind == GUEST_FILE_NATIVE && (!res.metadata || path_handle(&res).mount < 0)) {
        char mname[256];
        if (memfd_get_seals((int)res.handle, NULL, mname, sizeof(mname)) == 0) {
            snprintf(out, cap, "/memfd:%s (deleted)", mname);
            return 0;
        }
        return -1;
    }
    if ((res.kind != GUEST_FILE_DIRECTORY && res.kind != GUEST_FILE_NATIVE) || !res.metadata)
        return -1;
    RootfsReply reply;
    if (describe_path(path_handle(&res), &reply)) return -1;
    size_t len = strlen(reply.path);
    if (len >= cap) len = cap - 1;
    memcpy(out, reply.path, len);
    out[len] = '\0';
    return 0;
}

static int64_t darwin_vfs_reopen_fd(GuestFdResource resource, int dir_required, uint64_t flags) {
    if (resource.kind != GUEST_FILE_NATIVE && resource.kind != GUEST_FILE_DIRECTORY)
        return KERNEL_VFS_PASSTHROUGH;
    int source = (int)resource.handle;
    struct stat identity, reopened;
    if (fstat(source, &identity)) return -darwin_linux_errno(errno);
    if (!S_ISREG(identity.st_mode) && !S_ISDIR(identity.st_mode)) return KERNEL_VFS_PASSTHROUGH;
    if (flags & LINUX_O_NOFOLLOW) return -LINUX_ELOOP;
    if ((flags & (LINUX_O_CREAT | LINUX_O_EXCL)) == (LINUX_O_CREAT | LINUX_O_EXCL)) return -LINUX_EEXIST;
    if ((dir_required || (flags & LINUX_O_DIRECTORY)) && !S_ISDIR(identity.st_mode)) return -LINUX_ENOTDIR;
    if ((flags & KOPEN_ACCMODE) == KOPEN_ACCMODE) return -LINUX_EINVAL;
    if (flags & ~(uint64_t)(KOPEN_ACCMODE | LINUX_O_CREAT | LINUX_O_EXCL | LINUX_O_TRUNC |
                           LINUX_O_APPEND | LINUX_O_NONBLOCK | LINUX_O_DIRECTORY | LINUX_O_NOCTTY |
                           LINUX_O_CLOEXEC | LINUX_O_PATH | LINUX_O_LARGEFILE)) return -LINUX_EINVAL;

    int native = (int)(flags & KOPEN_ACCMODE);
    if (flags & LINUX_O_APPEND) native |= O_APPEND;
    if (flags & LINUX_O_NONBLOCK) native |= O_NONBLOCK;
    int file = -1, mount = -1;
    RootfsHandle original = resource.metadata ? path_handle(&resource) : ROOTFS_ROOT;
    if (original.mount < 0 && S_ISREG(identity.st_mode)) {
        file = rootfs_reopen_memfd(task.broker, source, native);
        if (file < 0) {
            int error = errno;
            if (error != ENOENT || memfd_get_seals(source, NULL, NULL, 0) == 0 || guest_jit_backing_fd(source))
                return -darwin_linux_errno(error);
        }
    }
    if (file < 0) {
        RootfsReply path, reply;
        if (original.mount < 0) return KERNEL_VFS_PASSTHROUGH;
        int error = describe_path(original, &path);
        if (error) return error;
        if (S_ISDIR(identity.st_mode)) native |= O_DIRECTORY;
        if (rootfs_at(task.rootfs, ROOTFS_OPEN, ROOTFS_ROOT, path.path, ROOTFS_ROOT, "",
                      native, 0, &reply, &file)) return -darwin_linux_errno(errno);
        if (file < 0) return -LINUX_EIO;
        mount = reply.mount;
    }

    int error = fstat(file, &reopened) ? errno : 0;
    if (!error && (reopened.st_dev != identity.st_dev || reopened.st_ino != identity.st_ino)) error = ENOENT;
    if (!error && (flags & LINUX_O_TRUNC)) {
        uint32_t seals;
        if (memfd_get_seals(file, &seals, NULL, 0) == 0 &&
            ((seals & LINUX_F_SEAL_WRITE) || ((seals & LINUX_F_SEAL_SHRINK) && reopened.st_size))) error = EPERM;
        else if (ftruncate(file, 0)) error = errno;
    }
    GuestFdResource result = darwin_native_file(file);
    if (!error && (mount >= 0 || (flags & LINUX_O_PATH))) {
        GuestVfsFile *metadata = malloc(sizeof(*metadata));
        if (!metadata) error = ENOMEM;
        else {
            *metadata = (GuestVfsFile){.mount = mount, .listing = -1,
                .path_flags = flags & LINUX_O_PATH ? (unsigned)(flags & ~LINUX_O_CLOEXEC) : 0};
            result.metadata = metadata;
            if (S_ISDIR(identity.st_mode)) result.kind = GUEST_FILE_DIRECTORY;
        }
    }
    if (error) {
        close(file);
        return -darwin_linux_errno(error);
    }
    return register_opened(result, flags);
}

static int resolve_abs_guest_path(const GuestPath *gp, char out[KERNEL_VFS_PATH_MAX], int *dir_req) {
    if (gp->name[0] == '/' || gp->start.fd < 0)
        return kernel_vfs_normalize("/", gp->name, out, KERNEL_VFS_PATH_MAX, dir_req);
    RootfsReply base;
    if (describe_path(gp->start, &base)) return -LINUX_ENOENT;
    return kernel_vfs_normalize(base.path, gp->name, out, KERNEL_VFS_PATH_MAX, dir_req);
}

static int64_t open_guest(int dir, uint64_t address, uint64_t flags, mode_t mode) {
    GuestPath path;
    int error = guest_path(dir, address, &path);
    if (error) return error;
    if (flags & LINUX_O_PATH)
        flags &= LINUX_O_PATH | LINUX_O_DIRECTORY | LINUX_O_NOFOLLOW | LINUX_O_CLOEXEC;
    char abs_path[KERNEL_VFS_PATH_MAX];
    int dir_req = 0;
    const int has_absolute = resolve_abs_guest_path(&path, abs_path, &dir_req) == 0;
    if (has_absolute) {
        int64_t vfd = kernel_vfs_try_open(&vfs, abs_path, dir_req, flags, (uint32_t)mode);
        if (vfd != KERNEL_VFS_PASSTHROUGH) return vfd;
    }
    if (task.rootfs >= 0 && !(flags & LINUX_O_PATH)) {
        int64_t device = open_path_device(&path, flags);
        if (device != INT64_MIN) return device;
    }
    if ((flags & 3) == 3 ||
        (flags & ~(UINT64_C(3) | LINUX_O_CREAT | LINUX_O_EXCL | LINUX_O_NOCTTY | LINUX_O_TRUNC |
                   LINUX_O_APPEND | LINUX_O_NONBLOCK | LINUX_O_DIRECTORY | LINUX_O_NOFOLLOW |
                   LINUX_O_DIRECT | LINUX_O_LARGEFILE | LINUX_O_CLOEXEC | LINUX_O_PATH |
                   KOPEN_DSYNC | KOPEN_SYNC_BIT | KOPEN_NOATIME))) return -LINUX_EINVAL;
    if ((flags & (LINUX_O_DIRECTORY | LINUX_O_CREAT)) == (LINUX_O_DIRECTORY | LINUX_O_CREAT)) return -22;
    int native = (int)(flags & 3);
    if (flags & LINUX_O_CREAT) native |= O_CREAT;
    if (flags & LINUX_O_EXCL) native |= O_EXCL;
    if (flags & LINUX_O_TRUNC) native |= O_TRUNC;
    if (flags & LINUX_O_APPEND) native |= O_APPEND;
    if (flags & LINUX_O_NONBLOCK) native |= O_NONBLOCK;
    if (flags & LINUX_O_DIRECTORY) native |= O_DIRECTORY;
    if (flags & LINUX_O_NOFOLLOW) native |= O_NOFOLLOW;
    if ((flags & (LINUX_O_PATH | LINUX_O_NOFOLLOW)) == (LINUX_O_PATH | LINUX_O_NOFOLLOW))
        native |= O_SYMLINK;
    RootfsReply reply;
    int file;
    if (rootfs_at(task.rootfs, ROOTFS_OPEN, path.start, path.name, ROOTFS_ROOT, "", native, mode & ~task.file_mask, &reply, &file))
        return -darwin_linux_errno(errno);
    if (file < 0) return -5;
    size_t link_length = native & O_SYMLINK ? strlen(reply.path) : 0;
    GuestVfsFile *metadata = malloc(sizeof(*metadata) + link_length);
    if (!metadata) {
        close(file);
        return -12;
    }
    *metadata = (GuestVfsFile){.mount = reply.mount, .listing = -1,
                              .path_flags = flags & LINUX_O_PATH ? (unsigned)(flags & ~LINUX_O_CLOEXEC) : 0,
                              .link_length = (unsigned)link_length};
    if (link_length) memcpy(metadata->link_target, reply.path, link_length);
    GuestFdResource resource = darwin_native_file(file);
    struct stat opened_st;
    if (reply.directory) resource.kind = GUEST_FILE_DIRECTORY;
    else if (fstat(file, &opened_st) == 0 && S_ISFIFO(opened_st.st_mode)) {
        resource.kind = GUEST_FILE_STREAM;
        (void)fcntl(file, F_SETNOSIGPIPE, 1);
    }
    resource.metadata = metadata;
    return register_opened(resource, flags);
}

static KernelStat kernel_stat_from_darwin(struct stat info) {
    KernelStat st = {
        .dev = (uint32_t)info.st_dev,
        .ino = info.st_ino,
        .nlink = info.st_nlink,
        .mode = info.st_mode,
        .uid = guest_effective_uid(),
        .gid = guest_effective_gid(),
        .rdev = (uint32_t)info.st_rdev,
        .size = info.st_size,
        .blksize = info.st_blksize,
        .blocks = info.st_blocks,
        .atime = {info.st_atimespec.tv_sec, info.st_atimespec.tv_nsec},
        .mtime = {info.st_mtimespec.tv_sec, info.st_mtimespec.tv_nsec},
        .ctime = {info.st_ctimespec.tv_sec, info.st_ctimespec.tv_nsec},
        .btime = {info.st_birthtimespec.tv_sec, info.st_birthtimespec.tv_nsec},
        .has_btime = (info.st_birthtimespec.tv_sec || info.st_birthtimespec.tv_nsec) ? 1 : 0,
        .dev_major = (uint32_t)major(info.st_dev),
        .dev_minor = (uint32_t)minor(info.st_dev),
        .rdev_major = (uint32_t)major(info.st_rdev),
        .rdev_minor = (uint32_t)minor(info.st_rdev),
    };
    return st;
}

static int emit_stat(struct stat info, uint64_t address) {
    GuestAddress out = {address};
    if (guest_memory_access_prefix(task.memory, out, sizeof(LinuxStatAArch64), GUEST_WRITE) != sizeof(LinuxStatAArch64))
        return -LINUX_EFAULT;
    KernelStat ks = kernel_stat_from_darwin(info);
    LinuxStatAArch64 value;
    abi_encode_stat_aarch64(&ks, &value);
    memcpy(guest_memory_data(task.memory, address), &value, sizeof(value));
    return 0;
}

static int fd_status(int fd, struct stat *info) {
    const GuestFdResource *resource = guest_fd_get(&task.files, fd);
    if (!resource) return -9;
    if (darwin_event_resource(*resource)) {
        *info = (struct stat){.st_mode = 0600, .st_nlink = 1, .st_blksize = 4096};
        return 0;
    }
    int native = guest_socket_resource(*resource) ? (int)guest_socket_handle(*resource) : (int)resource->handle;
    if (fstat(native, info)) return -darwin_linux_errno(errno);
    if (resource->kind == GUEST_FILE_NATIVE && info->st_nlink && S_ISREG(info->st_mode) &&
        (!resource->metadata || path_handle(resource).mount < 0) &&
        (memfd_get_seals(native, NULL, NULL, 0) == 0 || guest_jit_backing_fd(native))) info->st_nlink = 0;
    return 0;
}

static int emit_kernel_stat(const KernelStat *ks, uint64_t address) {
    if (guest_memory_access_prefix(task.memory, (GuestAddress){address}, sizeof(LinuxStatAArch64), GUEST_WRITE) != sizeof(LinuxStatAArch64))
        return -LINUX_EFAULT;
    LinuxStatAArch64 value;
    abi_encode_stat_aarch64(ks, &value);
    memcpy(guest_memory_data(task.memory, address), &value, sizeof(value));
    return 0;
}

static int stat_guest_fd(int fd, uint64_t address) {
    const GuestFdResource *resource = guest_fd_get(&task.files, fd);
    if (!resource) return -LINUX_EBADF;
    if (resource->kind == GUEST_FILE_KERNEL && resource->ops && resource->ops->stat) {
        KernelStat ks;
        int err = resource->ops->stat(resource->metadata, &ks);
        return err ? err : emit_kernel_stat(&ks, address);
    }
    struct stat info;
    int error = fd_status(fd, &info);
    return error ? error : emit_stat(info, address);
}

static int path_status(int dir, uint64_t address, uint64_t flags, struct stat *info) {
    GuestPath path;
    int error = guest_path(dir, address, &path);
    if (error) return error;
    if (!path.name[0] && (flags & LINUX_AT_EMPTY_PATH)) {
        if (dir != LINUX_AT_FDCWD) return fd_status(dir, info);
        path.start = task.cwd;
        strcpy(path.name, ".");
    }
    RootfsReply reply;
    int file;
    enum RootfsQuery query = flags & LINUX_AT_SYMLINK_NOFOLLOW ? ROOTFS_LSTAT : ROOTFS_STAT;
    if (rootfs_at(task.rootfs, query, path.start, path.name, ROOTFS_ROOT, "", 0, 0, &reply, &file))
        return -darwin_linux_errno(errno);
    *info = reply.info;
    return 0;
}

static int stat_guest_path(int dir, uint64_t address, uint64_t out, uint64_t flags) {
    if (flags & ~(LINUX_AT_EMPTY_PATH | LINUX_AT_SYMLINK_NOFOLLOW)) return -LINUX_EINVAL;
    GuestPath gp;
    int gerr = guest_path(dir, address, &gp);
    if (!gerr) {
        if (!gp.name[0] && (flags & LINUX_AT_EMPTY_PATH)) {
            if (dir != LINUX_AT_FDCWD) return stat_guest_fd(dir, out);
            if (task.virtual_cwd[0]) strcpy(gp.name, task.virtual_cwd);
        }
        char abs_path[KERNEL_VFS_PATH_MAX];
        if (gp.name[0] && resolve_abs_guest_path(&gp, abs_path, NULL) == 0) {
            KernelStat ks;
            int64_t vr = kernel_vfs_try_stat(&vfs, abs_path, (flags & LINUX_AT_SYMLINK_NOFOLLOW) != 0, &ks);
            if (vr != KERNEL_VFS_PASSTHROUGH) return vr < 0 ? (int)vr : emit_kernel_stat(&ks, out);
        }
    }
    struct stat info;
    int error = path_status(dir, address, flags, &info);
    return error ? error : emit_stat(info, out);
}

static int statx_guest(int dir, uint64_t address, uint64_t flags, uint64_t mask, uint64_t output) {
    enum { AT_NO_AUTOMOUNT = 0x800, STATX_SYNC_FLAGS = 0x6000 };
    if ((flags & ~(LINUX_AT_EMPTY_PATH | LINUX_AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT | STATX_SYNC_FLAGS)) ||
        (flags & STATX_SYNC_FLAGS) == STATX_SYNC_FLAGS || (mask & UINT64_C(0x80000000))) return -LINUX_EINVAL;
    GuestPath gp;
    if (guest_path(dir, address, &gp) == 0) {
        if (!gp.name[0] && (flags & LINUX_AT_EMPTY_PATH) && dir == LINUX_AT_FDCWD && task.virtual_cwd[0])
            strcpy(gp.name, task.virtual_cwd);
        if (!gp.name[0] && (flags & LINUX_AT_EMPTY_PATH) && dir != LINUX_AT_FDCWD) {
            const GuestFdResource *res = guest_fd_get(&task.files, dir);
            if (res && res->kind == GUEST_FILE_KERNEL && res->ops && res->ops->stat) {
                KernelStat ks;
                int err = res->ops->stat(res->metadata, &ks);
                if (err) return err;
                if (guest_memory_access_prefix(task.memory, (GuestAddress){output}, sizeof(LinuxStatx), GUEST_WRITE) != sizeof(LinuxStatx))
                    return -LINUX_EFAULT;
                LinuxStatx value;
                abi_encode_statx(&ks, &value);
                memcpy(guest_memory_data(task.memory, output), &value, sizeof(value));
                return 0;
            }
        } else if (gp.name[0]) {
            char abs_path[KERNEL_VFS_PATH_MAX];
            if (resolve_abs_guest_path(&gp, abs_path, NULL) == 0) {
                KernelStat ks;
                int64_t vr = kernel_vfs_try_stat(&vfs, abs_path, (flags & LINUX_AT_SYMLINK_NOFOLLOW) != 0, &ks);
                if (vr != KERNEL_VFS_PASSTHROUGH) {
                    if (vr < 0) return (int)vr;
                    if (guest_memory_access_prefix(task.memory, (GuestAddress){output}, sizeof(LinuxStatx), GUEST_WRITE) != sizeof(LinuxStatx))
                        return -LINUX_EFAULT;
                    LinuxStatx value;
                    abi_encode_statx(&ks, &value);
                    memcpy(guest_memory_data(task.memory, output), &value, sizeof(value));
                    return 0;
                }
            }
        }
    }
    struct stat info;
    int error = path_status(dir, address, flags, &info);
    if (error) return error;
    if (guest_memory_access_prefix(task.memory, (GuestAddress){output}, sizeof(LinuxStatx), GUEST_WRITE) != sizeof(LinuxStatx))
        return -LINUX_EFAULT;
    KernelStat ks = kernel_stat_from_darwin(info);
    LinuxStatx value;
    abi_encode_statx(&ks, &value);
    memcpy(guest_memory_data(task.memory, output), &value, sizeof(value));
    return 0;
}

static int emit_statfs_from_fd(int native_fd, uint64_t output) {
    if (guest_memory_access_prefix(task.memory, (GuestAddress){output}, sizeof(LinuxStatfs), GUEST_WRITE) != sizeof(LinuxStatfs))
        return -LINUX_EFAULT;
    KernelStatfs fs = {
        .f_type = LINUX_EXT4_SUPER_MAGIC,
        .f_bsize = 4096,
        .f_blocks = 1024 * 1024,
        .f_bfree = 512 * 1024,
        .f_bavail = 512 * 1024,
        .f_files = 1024 * 1024,
        .f_ffree = 512 * 1024,
        .f_namelen = 255,
        .f_frsize = 4096,
    };
    struct statfs native;
    if (native_fd >= 0 && fstatfs(native_fd, &native) == 0) {
        fs.f_bsize = native.f_bsize ? (int64_t)native.f_bsize : 4096;
        fs.f_frsize = fs.f_bsize;
        fs.f_blocks = native.f_blocks;
        fs.f_bfree = native.f_bfree;
        fs.f_bavail = native.f_bavail;
        fs.f_files = native.f_files;
        fs.f_ffree = native.f_ffree;
        fs.f_fsid[0] = native.f_fsid.val[0];
        fs.f_fsid[1] = native.f_fsid.val[1];
    }
    LinuxStatfs wire;
    abi_encode_statfs(&fs, &wire);
    memcpy(guest_memory_data(task.memory, output), &wire, sizeof(wire));
    return 0;
}

static int statfs_guest_path(uint64_t path_addr, uint64_t output) {
    GuestPath path;
    int error = guest_path(LINUX_AT_FDCWD, path_addr, &path);
    if (error) return error;
    char abs_path[KERNEL_VFS_PATH_MAX];
    if (resolve_abs_guest_path(&path, abs_path, NULL) == 0) {
        KernelStatfs kfs;
        int64_t vr = kernel_vfs_try_statfs(&vfs, abs_path, &kfs);
        if (vr != KERNEL_VFS_PASSTHROUGH) {
            if (vr < 0) return (int)vr;
            if (guest_memory_access_prefix(task.memory, (GuestAddress){output}, sizeof(LinuxStatfs), GUEST_WRITE) != sizeof(LinuxStatfs))
                return -LINUX_EFAULT;
            LinuxStatfs wire;
            abi_encode_statfs(&kfs, &wire);
            memcpy(guest_memory_data(task.memory, output), &wire, sizeof(wire));
            return 0;
        }
    }
    RootfsReply reply;
    int file = -1;
    if (rootfs_at(task.rootfs, ROOTFS_STAT, path.start, path.name, ROOTFS_ROOT, "", 0, 0, &reply, &file))
        return -darwin_linux_errno(errno);
    if (file >= 0) close(file);
    return emit_statfs_from_fd(task.cwd.fd, output);
}

static int statfs_guest_fd(int fd, uint64_t output) {
    const GuestFdResource *resource = guest_fd_get(&task.files, fd);
    if (!resource) return -LINUX_EBADF;
    if (resource->kind == GUEST_FILE_KERNEL && resource->ops && resource->ops->statfs) {
        if (guest_memory_access_prefix(task.memory, (GuestAddress){output}, sizeof(LinuxStatfs), GUEST_WRITE) != sizeof(LinuxStatfs))
            return -LINUX_EFAULT;
        KernelStatfs kfs;
        int err = resource->ops->statfs(resource->metadata, &kfs);
        if (err) return err;
        LinuxStatfs wire;
        abi_encode_statfs(&kfs, &wire);
        memcpy(guest_memory_data(task.memory, output), &wire, sizeof(wire));
        return 0;
    }
    int native = (resource->kind == GUEST_FILE_NATIVE || resource->kind == GUEST_FILE_DIRECTORY)
                     ? (int)resource->handle : -1;
    return emit_statfs_from_fd(native, output);
}

static int64_t pread_pwrite_guest(int fd, uint64_t buf_addr, size_t count, int64_t offset, int writing) {
    const GuestFdResource *resource = guest_fd_get(&task.files, fd);
    if (!resource || darwin_path_only(*resource)) return -LINUX_EBADF;
    if (resource->kind == GUEST_FILE_KERNEL && resource->ops) {
        void *data = guest_memory_data(task.memory, buf_addr);
        if (writing) return resource->ops->pwrite ? resource->ops->pwrite(resource->metadata, data, count, offset) : -LINUX_ESPIPE;
        return resource->ops->pread ? resource->ops->pread(resource->metadata, data, count, offset) : -LINUX_ESPIPE;
    }
    if (resource->kind == GUEST_FILE_DIRECTORY) return -LINUX_EISDIR;
    if (guest_socket_resource(*resource) || darwin_event_resource(*resource) ||
        resource->kind == GUEST_FILE_STREAM || resource->kind == GUEST_FILE_PTY_MASTER ||
        resource->kind == GUEST_FILE_PTY_SLAVE)
        return -LINUX_ESPIPE;
    int native = (int)resource->handle;
    if (writing && guest_jit_backing_fd(native)) return -LINUX_EBADF;
    if (!count) return 0;
    void *data = guest_memory_data(task.memory, buf_addr);
    if (!writing) {
        uint64_t start = file_io_start();
        ssize_t result = pread(native, data, count, (off_t)offset);
        int error = errno;
        trace_file_io("pread", start);
        return result < 0 ? -darwin_linux_errno(error) : result;
    }

    // Snapshot the source before another guest thread can replace its mapping.
    // Mach can copy the range without taking a user-space fault on the source.
    vm_offset_t snapshot;
    mach_msg_type_number_t snapshot_size;
    kern_return_t copied = mach_vm_read(mach_task_self(), (mach_vm_address_t)(uintptr_t)data,
                                        count, &snapshot, &snapshot_size);
    if (copied == KERN_NO_SPACE || copied == KERN_RESOURCE_SHORTAGE) return -LINUX_ENOMEM;
    if (copied != KERN_SUCCESS) return -LINUX_EFAULT;

    GuestFileDescription *file = guest_fd_acquire(&task.files, fd);
    unlock_for_io();
    uint64_t start = file_io_start();
    ssize_t result = pwrite(native, (const void *)(uintptr_t)snapshot, snapshot_size, (off_t)offset);
    int error = errno;
    trace_file_io("pwrite", start);
    mach_vm_deallocate(mach_task_self(), snapshot, snapshot_size);
    relock_after_io();
    guest_file_release(file);
    return result < 0 ? -darwin_linux_errno(error) : result;
}

static int chmod_guest_fd(int fd, mode_t mode) {
    const GuestFdResource *resource = guest_fd_get(&task.files, fd);
    if (!resource) return -9;
    if (darwin_path_only(*resource)) return -9;
    if ((resource->kind != GUEST_FILE_NATIVE && resource->kind != GUEST_FILE_DIRECTORY) || !resource->metadata)
        return -13;
    RootfsReply reply;
    int unused;
    return rootfs_at(task.rootfs, ROOTFS_CHMOD_FD, path_handle(resource), "", ROOTFS_ROOT, "", 0, mode, &reply, &unused)
        ? -darwin_linux_errno(errno) : 0;
}

static int is_virtual_nondir_child(const char *abs_path) {
    static const char *const devs[] = {
        "/dev/null/", "/dev/zero/", "/dev/full/", "/dev/random/", "/dev/urandom/", "/dev/tty/", "/dev/ptmx/",
    };
    for (size_t i = 0; i < sizeof(devs) / sizeof(devs[0]); ++i) {
        size_t n = strlen(devs[i]);
        if (strncmp(abs_path, devs[i], n) == 0) return 1;
    }
    return 0;
}

static int set_guest_times(int dir, uint64_t address, uint64_t values, uint64_t flags) {
    if (flags & ~(LINUX_AT_SYMLINK_NOFOLLOW | LINUX_AT_EMPTY_PATH)) return -LINUX_EINVAL;
    struct timespec times[2] = {{.tv_nsec = UTIME_NOW}, {.tv_nsec = UTIME_NOW}};
    if (values) {
        int64_t linux[2][2];
        if (guest_memory_access_prefix(task.memory, (GuestAddress){values}, sizeof(linux), GUEST_READ) != sizeof(linux))
            return -LINUX_EFAULT;
        memcpy(linux, guest_memory_data(task.memory, values), sizeof(linux));
        for (size_t i = 0; i < 2; ++i) {
            int64_t ns = linux[i][1];
            if (ns == 1073741823) ns = UTIME_NOW;
            else if (ns == 1073741822) ns = UTIME_OMIT;
            else if (ns < 0 || ns >= 1000000000) return -LINUX_EINVAL;
            times[i] = (struct timespec){linux[i][0], ns};
        }
    }
    int both_omit = (times[0].tv_nsec == UTIME_OMIT && times[1].tv_nsec == UTIME_OMIT);
    GuestPath path = {0};
    int by_fd = -1;
    if (address) {
        int error = guest_path(dir, address, &path);
        if (error) return error;
        if (!path.name[0]) {
            if (!(flags & LINUX_AT_EMPTY_PATH)) return -LINUX_ENOENT;
            if (dir == LINUX_AT_FDCWD) return -LINUX_EINVAL;
            const GuestFdResource *resource = guest_fd_get(&task.files, dir);
            if (!resource || darwin_path_only(*resource)) return -LINUX_EBADF;
            if (resource->kind != GUEST_FILE_NATIVE && resource->kind != GUEST_FILE_DIRECTORY)
                return -LINUX_EINVAL;
            by_fd = (int)resource->handle;
        } else {
            if (both_omit) return 0;
            char abs_path[KERNEL_VFS_PATH_MAX];
            if (resolve_abs_guest_path(&path, abs_path, NULL) == 0 && is_virtual_nondir_child(abs_path))
                return -LINUX_ENOTDIR;
        }
    } else {
        if (dir == LINUX_AT_FDCWD) return -LINUX_EFAULT;
        const GuestFdResource *resource = guest_fd_get(&task.files, dir);
        if (!resource || darwin_path_only(*resource)) return -LINUX_EBADF;
        if (resource->kind != GUEST_FILE_NATIVE && resource->kind != GUEST_FILE_DIRECTORY)
            return -LINUX_EINVAL;
        by_fd = (int)resource->handle;
    }
    if (both_omit) return 0;
    if (by_fd >= 0)
        return futimens(by_fd, times) ? -darwin_linux_errno(errno) : 0;
    int native_flags = flags & LINUX_AT_SYMLINK_NOFOLLOW ? AT_SYMLINK_NOFOLLOW : 0;
    return rootfs_request_times(task.rootfs, path.start, path.name, native_flags, times)
        ? -darwin_linux_errno(errno) : 0;
}

static int access_guest_path(int dir, uint64_t address, uint64_t mode, uint64_t flags) {
    if ((mode & ~UINT64_C(7)) || (flags & ~(LINUX_AT_EACCESS | LINUX_AT_SYMLINK_NOFOLLOW))) return -LINUX_EINVAL;
    GuestPath path;
    int error = guest_path(dir, address, &path);
    if (error) return error;
    char abs_path[KERNEL_VFS_PATH_MAX];
    if (resolve_abs_guest_path(&path, abs_path, NULL) == 0) {
        int64_t vr = kernel_vfs_try_access(&vfs, abs_path, (uint32_t)mode, 0, 0);
        if (vr != KERNEL_VFS_PASSTHROUGH) return (int)vr;
    }
    RootfsReply reply;
    int file;
    enum RootfsQuery query = flags & LINUX_AT_SYMLINK_NOFOLLOW ? ROOTFS_LSTAT : ROOTFS_STAT;
    if (rootfs_at(task.rootfs, query, path.start, path.name, ROOTFS_ROOT, "", 0, 0, &reply, &file))
        return -darwin_linux_errno(errno);
    if ((mode & 2) && !reply.writable) return -30;
    if (((mode & 1) && !(reply.info.st_mode & 0111)) || ((mode & 2) && !(reply.info.st_mode & 0222)) ||
        ((mode & 4) && !(reply.info.st_mode & 0444))) return -13;
    return 0;
}

static int set_virtual_cwd(const char *path) {
    if (task.cwd.fd >= 0) close(task.cwd.fd);
    task.cwd = ROOTFS_ROOT;
    strcpy(task.virtual_cwd, path);
    return 0;
}

static int chdir_guest(int dir, uint64_t address) {
    GuestPath path;
    if (address) {
        int error = guest_path(LINUX_AT_FDCWD, address, &path);
        if (error) return error;
        char absolute[KERNEL_VFS_PATH_MAX];
        if (resolve_abs_guest_path(&path, absolute, NULL) == 0) {
            KernelStat info;
            int64_t result = kernel_vfs_try_stat(&vfs, absolute, 0, &info);
            if (result != KERNEL_VFS_PASSTHROUGH) {
                if (result < 0) return (int)result;
                if (!S_ISDIR(info.mode)) return -LINUX_ENOTDIR;
                // /proc/self names the process at lookup time, including after fork.
                if (!strncmp(absolute, "/proc/", 6)) {
                    const char *entry = absolute + 6;
                    size_t length = strcspn(entry, "/");
                    if ((length == 4 && !memcmp(entry, "self", 4)) ||
                        (length == 11 && !memcmp(entry, "thread-self", 11))) {
                        char resolved[ROOTFS_PATH_MAX];
                        int n = snprintf(resolved, sizeof(resolved), "/proc/%d%s", (int)getpid(), entry + length);
                        if (n < 0 || (size_t)n >= sizeof(resolved)) return -LINUX_ENAMETOOLONG;
                        return set_virtual_cwd(resolved);
                    }
                }
                return set_virtual_cwd(absolute);
            }
        }
    } else {
        const GuestFdResource *resource = guest_fd_get(&task.files, dir);
        if (!resource) return -9;
        char virtual_path[128];
        if (kernel_vfs_dir_path(*resource, virtual_path, sizeof(virtual_path)) == 0)
            return set_virtual_cwd(virtual_path);
        if (resource->kind != GUEST_FILE_DIRECTORY) return -20;
        path.start = path_handle(resource);
        strcpy(path.name, ".");
    }
    RootfsReply reply;
    int file;
    if (rootfs_at(task.rootfs, ROOTFS_CWD, path.start, path.name, ROOTFS_ROOT, "", 0, 0, &reply, &file))
        return -darwin_linux_errno(errno);
    if (file < 0) return -5;
    if (task.cwd.fd >= 0) close(task.cwd.fd);
    task.cwd = (RootfsHandle){file, reply.mount};
    task.virtual_cwd[0] = '\0';
    return 0;
}

static int64_t getcwd_guest(uint64_t address, uint64_t capacity) {
    RootfsReply reply;
    int error = describe_cwd(&reply);
    if (error) return error;
    size_t length = strlen(reply.path) + 1;
    if (length > capacity) return -34;
    if (guest_memory_access_prefix(task.memory, (GuestAddress){address}, length, GUEST_WRITE) != length)
        return -14;
    memcpy(guest_memory_data(task.memory, address), reply.path, length);
    return (int64_t)length;
}

static int readlink_guest(int dir, uint64_t address, uint64_t buffer, uint64_t capacity) {
    if ((int32_t)capacity <= 0) return -LINUX_EINVAL;
    capacity = (uint32_t)capacity;
    GuestPath path;
    int error = guest_path(dir, address, &path);
    if (error) return error;
    if (!path.name[0]) {
        if (dir == LINUX_AT_FDCWD) return -LINUX_ENOENT;
        const GuestFdResource *resource = guest_fd_get(&task.files, dir);
        if (!resource) return -LINUX_EBADF;
        if (!darwin_path_only(*resource)) return -LINUX_ENOENT;
        const GuestVfsFile *metadata = resource->metadata;
        if (!metadata->link_length) return -LINUX_ENOENT;
        size_t bytes = metadata->link_length < capacity ? metadata->link_length : (size_t)capacity;
        if (guest_memory_access_prefix(task.memory, (GuestAddress){buffer}, bytes, GUEST_WRITE) != bytes)
            return -LINUX_EFAULT;
        memcpy(guest_memory_data(task.memory, buffer), metadata->link_target, bytes);
        return (int)bytes;
    }
    RootfsReply reply;
    int file;
    if (!strcmp(path.name, "/proc/self/exe")) {
        if (task.executable.fd < 0) return -2;
        error = describe_path(task.executable, &reply);
        if (error) return error;
    } else {
        char abs_path[KERNEL_VFS_PATH_MAX];
        if (resolve_abs_guest_path(&path, abs_path, NULL) == 0) {
            char vbuf[ROOTFS_PATH_MAX];
            int64_t vn = kernel_vfs_try_readlink(&vfs, abs_path, vbuf, sizeof(vbuf));
            if (vn != KERNEL_VFS_PASSTHROUGH) {
                if (vn < 0) return (int)vn;
                size_t bytes = (size_t)vn < capacity ? (size_t)vn : (size_t)capacity;
                if (guest_memory_access_prefix(task.memory, (GuestAddress){buffer}, bytes, GUEST_WRITE) != bytes)
                    return -LINUX_EFAULT;
                if (bytes) memcpy(guest_memory_data(task.memory, buffer), vbuf, bytes);
                return (int)bytes;
            }
        }
        if (rootfs_at(task.rootfs, ROOTFS_READLINK, path.start, path.name, ROOTFS_ROOT, "", 0, 0, &reply, &file))
            return -darwin_linux_errno(errno);
    }
    size_t bytes = strlen(reply.path);
    if (capacity < bytes) bytes = (size_t)capacity;
    if (guest_memory_access_prefix(task.memory, (GuestAddress){buffer}, bytes, GUEST_WRITE) != bytes) return -14;
    if (bytes) memcpy(guest_memory_data(task.memory, buffer), reply.path, bytes);
    return (int)bytes;
}

static int directory_listing(const GuestFdResource *resource) {
    GuestVfsFile *file = resource->metadata;
    if (file->listing >= 0) return file->listing;
    RootfsReply reply;
    if (rootfs_at(task.rootfs, ROOTFS_LIST, path_handle(resource), ".", ROOTFS_ROOT, "", 0, 0, &reply, &file->listing))
        return -darwin_linux_errno(errno);
    return file->listing < 0 ? -5 : file->listing;
}

static int64_t getdents_guest(int fd, uint64_t address, uint64_t capacity) {
    const GuestFdResource *resource = guest_fd_get(&task.files, fd);
    if (!resource) return -LINUX_EBADF;
    if (darwin_path_only(*resource)) return -LINUX_EBADF;
    if (resource->kind == GUEST_FILE_KERNEL && resource->ops) {
        if (!resource->ops->getdents) return -LINUX_ENOTDIR;
        size_t wanted = capacity > INT32_MAX ? INT32_MAX : (size_t)capacity;
        size_t available = guest_memory_access_prefix(task.memory, (GuestAddress){address}, wanted, GUEST_WRITE);
        if (wanted && !available) return -LINUX_EFAULT;
        return resource->ops->getdents(resource->metadata, guest_memory_data(task.memory, address), available);
    }
    if (resource->kind != GUEST_FILE_DIRECTORY) return -20;
    size_t wanted = capacity > INT32_MAX ? INT32_MAX : (size_t)capacity;
    size_t available = guest_memory_access_prefix(task.memory, (GuestAddress){address}, wanted, GUEST_WRITE);
    if (wanted && !available) return -14;
    int native = directory_listing(resource);
    if (native < 0) return native;
    off_t offset = lseek(native, 0, SEEK_CUR);
    if (offset < 0) return -darwin_linux_errno(errno);
    size_t written = 0;
    unsigned char record[288];
    for (;;) {
        ssize_t first = pread(native, record, 19, offset);
        if (!first) break;
        if (first < 0) return -darwin_linux_errno(errno);
        if (first != 19) return -5;
        uint16_t size;
        memcpy(&size, record + 16, sizeof(size));
        if (size < 24 || size > sizeof(record) || (size & 7)) return -5;
        if (size > available - written) {
            if (!written) return available < wanted ? -14 : -22;
            break;
        }
        if (pread(native, record, size, offset) != size) return -5;
        memcpy((unsigned char *)guest_memory_data(task.memory, address) + written, record, size);
        written += size;
        offset += size;
    }
    if (lseek(native, offset, SEEK_SET) < 0) return -darwin_linux_errno(errno);
    return (int64_t)written;
}

typedef struct {
    int16_t l_type;
    int16_t l_whence;
    int32_t _pad0;
    int64_t l_start;
    int64_t l_len;
    int32_t l_pid;
    int32_t _pad1;
} LinuxFlock64;

_Static_assert(sizeof(LinuxFlock64) == 32, "Linux 64-bit struct flock layout");

static int fcntl_lock_guest(int native, uint64_t command, uint64_t argument) {
    LinuxFlock64 lf;
    if (guest_memory_access_prefix(task.memory, (GuestAddress){argument}, sizeof(lf), GUEST_READ) != sizeof(lf))
        return -LINUX_EFAULT;
    memcpy(&lf, guest_memory_data(task.memory, argument), sizeof(lf));
    short dtype;
    if (lf.l_type == 0) dtype = F_RDLCK;
    else if (lf.l_type == 1) dtype = F_WRLCK;
    else if (lf.l_type == 2) dtype = F_UNLCK;
    else return -LINUX_EINVAL;
    if (lf.l_whence < 0 || lf.l_whence > 2) return -LINUX_EINVAL;

    struct flock df = {
        .l_start = (off_t)lf.l_start,
        .l_len = (off_t)lf.l_len,
        .l_pid = (pid_t)lf.l_pid,
        .l_type = dtype,
        .l_whence = lf.l_whence,
    };
    int dcmd = (command == 5 || command == 36) ? F_GETLK :
               (command == 6 || command == 37) ? F_SETLK : F_SETLKW;
    int res, err = 0;
    if (dcmd == F_SETLKW) {
        guest_code_host_block();
        perf_process_unlock(task.lock);
        res = fcntl(native, dcmd, &df);
        err = errno;
        perf_process_lock(task.lock);
        guest_code_host_unblock();
    } else {
        res = fcntl(native, dcmd, &df);
        err = errno;
    }
    if (res < 0) return -darwin_linux_errno(err);
    if (dcmd == F_GETLK) {
        lf.l_type = (df.l_type == F_RDLCK) ? 0 : (df.l_type == F_WRLCK) ? 1 : 2;
        lf.l_whence = df.l_whence;
        lf.l_start = (int64_t)df.l_start;
        lf.l_len = (int64_t)df.l_len;
        lf.l_pid = (int32_t)df.l_pid;
        if (guest_memory_access_prefix(task.memory, (GuestAddress){argument}, sizeof(lf), GUEST_WRITE) != sizeof(lf))
            return -LINUX_EFAULT;
        memcpy(guest_memory_data(task.memory, argument), &lf, sizeof(lf));
    }
    return 0;
}

typedef struct {
    dev_t dev;
    ino_t ino;
    uint32_t seals;
    int active;
    char name[256];
} MemfdSealEntry;

static MemfdSealEntry memfd_seals[MEMFD_SEAL_SLOTS];
static size_t memfd_seal_cursor = 0;

static MemfdSealEntry *memfd_seal_find(dev_t dev, ino_t ino) {
    for (size_t i = 0; i < MEMFD_SEAL_SLOTS; ++i)
        if (memfd_seals[i].active && memfd_seals[i].dev == dev && memfd_seals[i].ino == ino)
            return &memfd_seals[i];
    return NULL;
}

static void memfd_seal_register(dev_t dev, ino_t ino, uint32_t initial_seals, const char *name) {
    MemfdSealEntry *e = memfd_seal_find(dev, ino);
    if (!e) {
        e = &memfd_seals[memfd_seal_cursor++ % MEMFD_SEAL_SLOTS];
        e->dev = dev;
        e->ino = ino;
        e->active = 1;
        e->name[0] = '\0';
    }
    e->seals = initial_seals;
    if (name) snprintf(e->name, sizeof(e->name), "%s", name);
}

static int memfd_get_seals(int nfd, uint32_t *seals_out, char *name_out, size_t name_cap) {
    struct stat st;
    if (fstat(nfd, &st) < 0) return -1;
    MemfdSealEntry *e = memfd_seal_find(st.st_dev, st.st_ino);
    uint32_t seals = 0;
    if (e) {
        seals = e->seals;
        if (name_out && name_cap) snprintf(name_out, name_cap, "%s", e->name);
    } else if (fgetxattr(nfd, "user.vmia.seals", &seals, sizeof(seals), 0, 0) == (ssize_t)sizeof(seals)) {
        char xname[256] = "";
        ssize_t nlen = fgetxattr(nfd, "user.vmia.mname", xname, sizeof(xname) - 1, 0, 0);
        if (nlen > 0) xname[nlen] = '\0';
        memfd_seal_register(st.st_dev, st.st_ino, seals, xname);
        if (name_out && name_cap) snprintf(name_out, name_cap, "%s", xname);
    } else {
        return -1;
    }
    if (seals_out) *seals_out = seals;
    return 0;
}

static int memfd_create_guest(uint64_t name_addr, uint64_t flags) {
    // Allow MFD_CLOEXEC(1) | MFD_ALLOW_SEALING(2) | MFD_NOEXEC_SEAL(8) | MFD_EXEC(16).
    if (flags & ~UINT64_C(0x1b)) return -LINUX_EINVAL;
    char label[250];
    int err = guest_copy_string(task.memory, name_addr, label, sizeof(label));
    if (err) return err;
    int fd = rootfs_request_memfd(task.broker);
    if (fd < 0) return -darwin_linux_errno(errno);
    struct stat info;
    if (fstat(fd, &info)) {
        int e = errno;
        close(fd);
        return -darwin_linux_errno(e);
    }
    uint32_t initial_seals = (flags & 2u) ? 0u : LINUX_F_SEAL_SEAL;
    if (flags & 8u) initial_seals |= LINUX_F_SEAL_EXEC;
    memfd_seal_register(info.st_dev, info.st_ino, initial_seals, label);
    (void)fsetxattr(fd, "user.vmia.seals", &initial_seals, sizeof(initial_seals), 0, 0);
    (void)fsetxattr(fd, "user.vmia.mname", label, strlen(label), 0, 0);
    return guest_fd_add(&task.files, darwin_native_file(fd), (flags & 1u) ? GUEST_FD_CLOEXEC : 0);
}

static int fcntl_guest(int fd, uint64_t command, uint64_t argument) {
    const GuestFdResource *resource = guest_fd_get(&task.files, fd);
    if (!resource) return -9;
    unsigned special = path_flags(*resource);
    if (special) return command == 3 ? (int)special : -9;
    if (command == 5 || command == 6 || command == 7 ||
        command == 36 || command == 37 || command == 38) {
        if (resource->kind != GUEST_FILE_NATIVE) return -LINUX_EINVAL;
        return fcntl_lock_guest((int)resource->handle, command, argument);
    }
    if (command == LINUX_F_ADD_SEALS || command == LINUX_F_GET_SEALS) {
        if (resource->kind != GUEST_FILE_NATIVE) return -LINUX_EINVAL;
        int nfd = (int)resource->handle;
        uint32_t seals = 0;
        if (memfd_get_seals(nfd, &seals, NULL, 0) < 0) return -LINUX_EINVAL;
        if (command == LINUX_F_GET_SEALS) return (int)seals;
        if (argument & ~UINT64_C(0x3f)) return -LINUX_EINVAL;
        int fl = fcntl(nfd, F_GETFL);
        if (fl < 0 || (fl & O_ACCMODE) == O_RDONLY) return -LINUX_EPERM;
        if (seals & LINUX_F_SEAL_SEAL) return -LINUX_EPERM;
        seals |= (uint32_t)argument;
        struct stat st;
        if (fstat(nfd, &st) == 0) {
            MemfdSealEntry *e = memfd_seal_find(st.st_dev, st.st_ino);
            if (e) e->seals = seals;
        }
        (void)fsetxattr(nfd, "user.vmia.seals", &seals, sizeof(seals), 0, 0);
        return 0;
    }
    if (command != 3 && command != 4) return -22; // F_GETFL and F_SETFL
    if (resource->kind == GUEST_FILE_KERNEL && resource->ops) {
        if (command == 3) return resource->ops->get_flags ? resource->ops->get_flags(resource->metadata) : 0;
        return resource->ops->set_flags ? resource->ops->set_flags(resource->metadata, (unsigned)argument) : -LINUX_EINVAL;
    }
    if (guest_socket_resource(*resource)) return guest_socket_fcntl(*resource, command, argument);
    if (darwin_event_resource(*resource)) return command == 3 ? darwin_event_flags(*resource) : -22;
    int native = (int)resource->handle;
    int flags = fcntl(native, F_GETFL);
    if (flags < 0) return -darwin_linux_errno(errno);
    if (command == 4) {
        int updated = (flags & ~(O_NONBLOCK | O_APPEND)) |
                      ((argument & LINUX_O_NONBLOCK) ? O_NONBLOCK : 0) |
                      ((argument & LINUX_O_APPEND) ? O_APPEND : 0);
        if (updated == flags || !fcntl(native, F_SETFL, updated)) return 0;
        return -darwin_linux_errno(errno);
    }
    int access = resource->kind == GUEST_FILE_DIRECTORY ? LINUX_O_DIRECTORY : flags & O_ACCMODE;
    return access | ((flags & O_NONBLOCK) ? LINUX_O_NONBLOCK : 0) | ((flags & O_APPEND) ? LINUX_O_APPEND : 0);
}

static int pipe_guest(uint64_t address, uint64_t flags) {
    if (flags & ~(LINUX_O_NONBLOCK | LINUX_O_CLOEXEC)) return -22;
    int fds[2];
    if (guest_memory_access_prefix(task.memory, (GuestAddress){address}, sizeof(fds), GUEST_WRITE) != sizeof(fds))
        return -14;
    int pipes[2];
    if (darwin_session_saving()) {
        int error = darwin_session_make_pipe(pipes, (flags & LINUX_O_NONBLOCK) != 0);
        if (error) return -darwin_linux_errno(error);
        error = darwin_session_track_pipe(pipes);
        if (error) { close(pipes[0]); close(pipes[1]); return -darwin_linux_errno(error); }
    } else if (pipe(pipes)) return -darwin_linux_errno(errno);
    for (size_t index = 0; index < 2; ++index) {
        if (fcntl(pipes[index], F_SETFD, FD_CLOEXEC) ||
            ((flags & LINUX_O_NONBLOCK) && fcntl(pipes[index], F_SETFL, O_NONBLOCK))) {
            int error = errno;
            close(pipes[0]);
            close(pipes[1]);
            return -darwin_linux_errno(error);
        }
    }
    (void)fcntl(pipes[1], F_SETNOSIGPIPE, 1);
    unsigned descriptor_flags = flags & LINUX_O_CLOEXEC ? GUEST_FD_CLOEXEC : 0;
    fds[0] = guest_fd_add(&task.files, darwin_stream_file(pipes[0]), descriptor_flags);
    if (fds[0] < 0) { close(pipes[1]); return fds[0]; }
    fds[1] = guest_fd_add(&task.files, darwin_stream_file(pipes[1]), descriptor_flags);
    if (fds[1] < 0) { guest_fd_close(&task.files, fds[0]); return fds[1]; }
    memcpy(guest_memory_data(task.memory, address), fds, sizeof(fds));
    return 0;
}

static int parse_shebang(int fd, char interp[256], char opt_arg[256], int *has_arg) {
    char buf[256];
    ssize_t n = pread(fd, buf, sizeof(buf) - 1, 0);
    if (n < 3 || buf[0] != '#' || buf[1] != '!') return 0;
    buf[n] = '\0';
    char *nl = memchr(buf, '\n', (size_t)n);
    if (nl) *nl = '\0';
    size_t len = strlen(buf);
    while (len > 2 && (buf[len - 1] == '\r' || buf[len - 1] == ' ' || buf[len - 1] == '\t'))
        buf[--len] = '\0';
    char *p = buf + 2;
    while (*p == ' ' || *p == '\t') ++p;
    if (!*p) return 0;
    char *sp = p;
    while (*sp && *sp != ' ' && *sp != '\t') ++sp;
    size_t ilen = (size_t)(sp - p);
    if (ilen == 0 || ilen >= 256) return 0;
    memcpy(interp, p, ilen);
    interp[ilen] = '\0';
    *has_arg = 0;
    while (*sp == ' ' || *sp == '\t') ++sp;
    if (*sp) {
        size_t alen = strlen(sp);
        if (alen >= 256) alen = 255;
        memcpy(opt_arg, sp, alen);
        opt_arg[alen] = '\0';
        *has_arg = 1;
    }
    return 1;
}

static int exec_guest(const uint64_t args[6]) {
    GuestPath path;
    int error = guest_path(LINUX_AT_FDCWD, args[0], &path);
    if (error) return error;
    // Resolve /proc/self/exe (and /proc/<pid>/exe) to the real guest executable path.
    if (strncmp(path.name, "/proc/", 6) == 0) {
        char self_pid_exe[64];
        snprintf(self_pid_exe, sizeof(self_pid_exe), "/proc/%d/exe", (int)getpid());
        if (strcmp(path.name, "/proc/self/exe") == 0 || strcmp(path.name, self_pid_exe) == 0) {
            RootfsReply exe_rep;
            if (task.executable.fd >= 0 && describe_path(task.executable, &exe_rep) == 0 && exe_rep.path[0]) {
                path.start = ROOTFS_ROOT;
                snprintf(path.name, sizeof(path.name), "%s", exe_rep.path);
            }
        }
    }
    RootfsReply reply;
    int file;
    if (rootfs_at(task.rootfs, ROOTFS_OPEN, path.start, path.name, ROOTFS_ROOT, "", O_RDONLY, 0, &reply, &file))
        return -darwin_linux_errno(errno);
    if (file < 0) return -5;
    if (reply.directory) { close(file); return -13; }
    size_t remaining = 256 * 1024;
    char *storage = malloc(remaining);
    if (!storage) { close(file); return -12; }
    char *cursor = storage;
    char *argv[520], *envp[512];
    size_t argc, envc;
    error = guest_copy_string_vector(task.memory, args[1], argv + 4, 512,
                                     &cursor, &remaining, &argc);
    if (!error)
        error = guest_copy_string_vector(task.memory, args[2], envp, sizeof(envp) / sizeof(envp[0]),
                                         &cursor, &remaining, &envc);
    char **final_argv = argv + 4;
    char exec_path[ROOTFS_PATH_MAX];
    snprintf(exec_path, sizeof(exec_path), "%s", path.name);

    // Handle Linux binfmt_script (#!interpreter [arg]) up to 4 levels deep.
    char interp_buf[4][256], arg_buf[4][256], script_buf[4][ROOTFS_PATH_MAX];
    for (int depth = 0; !error && depth < 4; ++depth) {
        struct stat st;
        if (fstat(file, &st) != 0 || !S_ISREG(st.st_mode)) break;
        if (task.rootfs >= 0 && !(st.st_mode & 0111)) { error = -LINUX_EACCES; break; }
        int has_arg = 0;
        if (!parse_shebang(file, interp_buf[depth], arg_buf[depth], &has_arg)) break;
        close(file);
        file = -1;
        snprintf(script_buf[depth], sizeof(script_buf[depth]), "%s", exec_path);
        // Replace argv[0] with script path and prepend interpreter [+ optional arg]
        if (!argc) {
            final_argv[0] = script_buf[depth];
            argc = 1;
        } else {
            final_argv[0] = script_buf[depth];
        }
        size_t extra = has_arg ? 2 : 1;
        if (final_argv - argv < (ptrdiff_t)extra) {
            if (argc + extra > 260) { error = -LINUX_E2BIG; break; }
            memmove(argv + extra, final_argv, argc * sizeof(char *));
            final_argv = argv;
        } else {
            final_argv -= extra;
        }
        final_argv[0] = interp_buf[depth];
        if (has_arg) final_argv[1] = arg_buf[depth];
        argc += extra;
        snprintf(exec_path, sizeof(exec_path), "%s", interp_buf[depth]);
        GuestPath interpreter = {.start = ROOTFS_ROOT};
        strcpy(interpreter.name, interp_buf[depth]);
        if (interpreter.name[0] != '/') {
            interpreter.start = task.cwd;
            if (task.virtual_cwd[0] && (error = path_from_virtual_dir(&interpreter, task.virtual_cwd))) break;
        }
        if (rootfs_at(task.rootfs, ROOTFS_OPEN, interpreter.start, interpreter.name, ROOTFS_ROOT, "", O_RDONLY, 0, &reply, &file)) {
            error = -darwin_linux_errno(errno);
            break;
        }
        if (file < 0) { error = -LINUX_EIO; break; }
        if (reply.directory) { close(file); file = -1; error = -LINUX_EACCES; break; }
    }

    int reference = -1;
    if (!error) {
        reference = fcntl(file, F_DUPFD_CLOEXEC, 0);
        if (reference < 0) error = -darwin_linux_errno(errno);
    }
    if (!error) {
        if (!argc) final_argv[argc++] = "";
        error = task.exec(file, exec_path, argc, final_argv, envc, envp);
        if (!error) {
            install_executable((RootfsHandle){reference, reply.mount});
            darwin_guest_set_proc_identity(argc, final_argv);
        }
        else close(reference);
    } else if (file >= 0) {
        close(file);
    }
    free(storage);
    return error;
}

static int wait_guest(int pid, uint64_t address, uint64_t options, uint64_t usage) {
    if (darwin_session && pid > 0) {
        pid = darwin_session_wait_host(pid);
        if (!pid) return -LINUX_ECHILD;
    }
    if (options & ~UINT64_C(0x4000000b)) return -22;
    int status = 0;
    if (address && guest_memory_access_prefix(task.memory, (GuestAddress){address}, sizeof(status), GUEST_WRITE)
                   != sizeof(status))
        return -14;
    if (usage && guest_memory_access_prefix(task.memory, (GuestAddress){usage}, 144, GUEST_WRITE) != 144)
        return -14;
    int flags = 0;
    if (options & 1) flags |= WNOHANG;
    if (options & 2) flags |= WUNTRACED;
    if (options & 8) flags |= WCONTINUED;
    struct rusage ru;
    memset(&ru, 0, sizeof(ru));
    pid_t result;
    int error = 0;
    if (!(flags & WNOHANG)) {
        for (;;) {
            guest_code_host_block();
            perf_process_unlock(task.lock);
            result = wait4(pid, &status, flags, usage ? &ru : NULL);
            error = errno;
            perf_process_lock(task.lock);
            guest_code_host_unblock();
            if (result >= 0 || error != EINTR) break;
            darwin_guest_drain_host_signals();
            // Do not spuriously fail wait4 with EINTR for default-ignored SIGCHLD/SIGURG/SIGWINCH.
            uint64_t p = kernel_signal_pending_hint(&sigstate) & ~signal_mask;
            uint64_t actionable = 0;
            while (p) {
                unsigned idx = (unsigned)__builtin_ctzll(p);
                p &= p - 1;
                int s = (int)(idx + 1);
                uint64_t h = task.signals[s].handler;
                if (h == 1) continue;
                if (h == 0 && (s == 17 || s == 18 || s == 23 || s == 28)) continue;
                actionable |= UINT64_C(1) << idx;
            }
            if (actionable || fixed_native_has_thread_pending()) break;
        }
    } else {
        result = wait4(pid, &status, flags, usage ? &ru : NULL);
        error = errno;
    }
    if (result < 0) return -darwin_linux_errno(error);
    if (darwin_session && result && (WIFEXITED(status) || WIFSIGNALED(status))) result = darwin_session_wait_guest(result);
    if (result && address) {
        int guest_status = 0;
        if (WIFEXITED(status)) guest_status = WEXITSTATUS(status) << 8;
        else if (WIFSIGNALED(status)) {
            int signal = darwin_darwin_to_linux_sig(WTERMSIG(status));
            guest_status = (signal & 0x7f) | (WCOREDUMP(status) ? 0x80 : 0);
        } else if (WIFSTOPPED(status)) {
            int signal = darwin_darwin_to_linux_sig(WSTOPSIG(status));
            guest_status = (signal << 8) | 0x7f;
        } else if (WIFCONTINUED(status)) guest_status = 0xffff;
        if (guest_memory_access_prefix(task.memory, (GuestAddress){address}, sizeof(guest_status), GUEST_WRITE) == sizeof(guest_status))
            memcpy(guest_memory_data(task.memory, address), &guest_status, sizeof(guest_status));
    }
    if (result && usage) {
        int64_t lru[18] = {
            ru.ru_utime.tv_sec, ru.ru_utime.tv_usec,
            ru.ru_stime.tv_sec, ru.ru_stime.tv_usec,
            ru.ru_maxrss / 1024, ru.ru_ixrss, ru.ru_idrss, ru.ru_isrss,
            ru.ru_minflt, ru.ru_majflt, ru.ru_nswap,
            ru.ru_inblock, ru.ru_oublock, ru.ru_msgsnd, ru.ru_msgrcv,
            ru.ru_nsignals, ru.ru_nvcsw, ru.ru_nivcsw,
        };
        if (guest_memory_access_prefix(task.memory, (GuestAddress){usage}, sizeof(lru), GUEST_WRITE) == sizeof(lru))
            memcpy(guest_memory_data(task.memory, usage), lru, sizeof(lru));
    }
    return result;
}

static int copy_guest_value(uint64_t address, void *value, size_t size, int writing) {
    if (guest_memory_access_prefix(task.memory, (GuestAddress){address}, size, writing ? GUEST_WRITE : GUEST_READ) != size)
        return -14;
    void *guest = guest_memory_data(task.memory, address);
    if (writing) memcpy(guest, value, size);
    else memcpy(value, guest, size);
    return 0;
}

static int64_t guest_ioctl(int fd, uint32_t request, uint64_t argument) {
    const GuestFdResource *file = guest_fd_get(&task.files, fd);
    if (!file || darwin_path_only(*file)) return -9;
    int master = file->kind == GUEST_FILE_PTY_MASTER;
    if (master || file->kind == GUEST_FILE_PTY_SLAVE) {
        const GuestPty *pty = file->metadata;
        JobRequest job = {.terminal = pty->number, .target = master};
        if (master && request == 0x80045430) {
            uint32_t number = pty->number;
            return copy_guest_value(argument, &number, sizeof(number), 1);
        }
        if (master && request == 0x40045431) {
            job.operation = JOB_TTY_LOCK;
            if (copy_guest_value(argument, &job.argument, sizeof(job.argument), 0)) return -14;
            return job_call(job, (int)file->handle, NULL);
        }
        if (master && request == 0x5441) return open_pty_peer(pty->number, argument);
        switch (request) {
        case 0x540e: // TIOCSCTTY
            if (master) return -25;
            if ((fcntl((int)file->handle, F_GETFL) & O_ACCMODE) == O_WRONLY) return -1;
            job.operation = JOB_TTY_ATTACH;
            return job_call(job, -1, NULL);
        case 0x5422: // TIOCNOTTY
            if (master) return -25;
            job.operation = JOB_TTY_DETACH;
            return job_call(job, -1, NULL);
        case 0x540f: case 0x5429: { // TIOCGPGRP, TIOCGSID
            job.operation = request == 0x540f ? JOB_TTY_GET_GROUP : JOB_TTY_GET_SESSION;
            int64_t result = job_call(job, -1, NULL);
            int32_t value = (int32_t)result;
            return result < 0 ? result : copy_guest_value(argument, &value, sizeof(value), 1);
        }
        case 0x5410: // TIOCSPGRP
            if (master) return -25;
            job.operation = JOB_TTY_SET_GROUP;
            if (copy_guest_value(argument, &job.argument, sizeof(job.argument), 0)) return -14;
            return job_call(job, -1, NULL);
        case 0x5414: // TIOCSWINSZ
            job.operation = JOB_TTY_SET_SIZE;
            if (copy_guest_value(argument, job.window, sizeof(job.window), 0)) return -14;
            return job_call(job, (int)file->handle, NULL);
        case 0x5401: { // TCGETS
            job.operation = JOB_TTY_GET_MODE;
            JobReply reply;
            int received;
            int error = instance_job_call(task.rootfs, job, (int)file->handle, &reply, &received);
            if (received >= 0) close(received);
            return error ? -darwin_linux_errno(error) :
                copy_guest_value(argument, &reply.mode, sizeof(reply.mode), 1);
        }
        case 0x5402: // TCSETS
            job.operation = JOB_TTY_SET_MODE;
            if (copy_guest_value(argument, &job.mode, sizeof(job.mode), 0)) return -14;
            return job_call(job, (int)file->handle, NULL);
        case 0x541b: { // FIONREAD
            job.operation = JOB_TTY_BYTES;
            int64_t result = job_call(job, (int)file->handle, NULL);
            int32_t bytes = (int32_t)result;
            return result < 0 ? result : copy_guest_value(argument, &bytes, sizeof(bytes), 1);
        }
        }
    }
    if (file->kind == GUEST_FILE_STREAM && request >= 0x5401 && request <= 0x5404) {
        LinuxTermios mode;
        int native = (int)file->handle;
        if (request == 0x5401) { // TCGETS on an inherited terminal.
            int error = darwin_tty_get_mode(native, &mode);
            return error ? -darwin_linux_errno(error) : copy_guest_value(argument, &mode, sizeof(mode), 1);
        }
        if (!isatty(native)) return -25;
        if (copy_guest_value(argument, &mode, sizeof(mode), 0)) return -14;
        static const int actions[] = {TCSANOW, TCSADRAIN, TCSAFLUSH};
        int action = (int)(request - 0x5402);
        int error = darwin_tty_set_mode(native, &mode, actions[action]);
        if ((error == EPERM || error == EACCES) && task.rootfs >= 0) {
            // A sandboxed worker can inspect a delegated terminal but Darwin
            // can deny changing its mode. The broker works on that same fd.
            return job_call((JobRequest){.operation = JOB_TTY_SET_STREAM_MODE, .argument = action, .mode = mode},
                            native, NULL);
        }
        return error ? -darwin_linux_errno(error) : 0;
    }
    if ((request == 0x5413 || request == 0x5414) &&
        (file->kind == GUEST_FILE_STREAM || master || file->kind == GUEST_FILE_PTY_SLAVE)) {
        struct winsize size;
        int output = request == 0x5413;
        if (!output && copy_guest_value(argument, &size, sizeof(size), 0)) return -14;
        if (ioctl((int)file->handle, output ? TIOCGWINSZ : TIOCSWINSZ, &size)) return -darwin_linux_errno(errno);
        return output ? copy_guest_value(argument, &size, sizeof(size), 1) : 0;
    }
    if (request == 0x541B && !darwin_event_resource(*file)) { // Linux FIONREAD
        int native_fd = guest_socket_resource(*file) ? (int)guest_socket_handle(*file) : (int)file->handle;
        int avail = 0;
        if (ioctl(native_fd, FIONREAD, &avail) < 0) return -darwin_linux_errno(errno);
        int32_t out_val = (int32_t)avail;
        return copy_guest_value(argument, &out_val, sizeof(out_val), 1);
    }
    if (request != 0x5421 || darwin_event_resource(*file)) return -25; // Linux FIONBIO
    int32_t enabled;
    if (copy_guest_value(argument, &enabled, sizeof(enabled), 0)) return -14;
    if (guest_socket_resource(*file)) return guest_socket_fcntl(*file, 4, enabled ? LINUX_O_NONBLOCK : 0);
    int native = (int)file->handle;
    int flags = fcntl(native, F_GETFL);
    if (flags < 0 || fcntl(native, F_SETFL, enabled ? flags | O_NONBLOCK : flags & ~O_NONBLOCK) < 0)
        return -darwin_linux_errno(errno);
    return 0;
}

static int guest_sigaction(uint64_t number, uint64_t input, uint64_t output, uint64_t size) {
    if (!number || number > 64 || size != sizeof(uint64_t) || (input && (number == 9 || number == 19)))
        return -22;
    LinuxSigAction action;
    if (input && copy_guest_value(input, &action, sizeof(action), 0)) return -14;
    if (output && copy_guest_value(output, &task.signals[number], sizeof(action), 1)) return -14;
    if (input) task.signals[number] = action;
    return 0;
}

static int guest_sigmask(uint64_t how, uint64_t input, uint64_t output, uint64_t size) {
    if (size != sizeof(uint64_t) || (input && how > 2)) return -22;
    uint64_t mask;
    if (input && copy_guest_value(input, &mask, sizeof(mask), 0)) return -14;
    if (output && copy_guest_value(output, &signal_mask, sizeof(mask), 1)) return -14;
    if (input) {
        mask &= ~((UINT64_C(1) << 8) | (UINT64_C(1) << 18));
        if (how == 0) signal_mask |= mask;
        else if (how == 1) signal_mask &= ~mask;
        else signal_mask = mask;
    }
    return 0;
}

uint64_t darwin_guest_signal_mask(void) {
    return signal_mask;
}

void darwin_guest_inherit_signal_mask(uint64_t mask) {
    signal_mask = mask & ~((UINT64_C(1) << 8) | (UINT64_C(1) << 18));
}

uint64_t darwin_guest_pending_signals(void) {
    darwin_guest_drain_host_signals();
    return kernel_signal_pending_hint(&sigstate);
}

LinuxSigAction darwin_guest_get_sigaction(int number) {
    if (number < 1 || number > 64) return (LinuxSigAction){0};
    return task.signals[number];
}

void darwin_guest_reset_sigaction(int number) {
    if (number >= 1 && number <= 64) task.signals[number] = (LinuxSigAction){0};
}

KernelSignalState *darwin_guest_signal_state(void) {
    return &sigstate;
}

int darwin_guest_queue_self_signal(int pid, int number) {
    if (number < 0 || number > 64) return -LINUX_EINVAL;
    if (pid != 0 && pid != getpid()) return -LINUX_ENOSYS;
    if (!number) return 0;
    if (task.signals[number].handler == 1 && !(signal_mask & (UINT64_C(1) << (number - 1))))
        return 0;
    return kernel_signal_queue(&sigstate, number, (uint32_t)getpid(), guest_effective_uid(), LINUX_SI_USER);
}

int darwin_guest_next_signal_info(LinuxSigAction *action, uint64_t *previous_mask,
                                  LinuxSignalfdSiginfo *info_out) {
    darwin_guest_drain_host_signals();
    for (;;) {
        LinuxSignalfdSiginfo info = {0};
        int number = kernel_signal_dequeue_masked(&sigstate, signal_mask, &info);
        if (!number) return 0;
        uint64_t bit = UINT64_C(1) << (unsigned)(number - 1);
        *action = task.signals[number];
        if (action->handler == 1) continue;
        *previous_mask = signal_mask;
        if (info_out) *info_out = info;
        if (action->handler > 1) {
            if (action->flags & LINUX_SA_RESETHAND) task.signals[number] = (LinuxSigAction){0};
            darwin_guest_inherit_signal_mask(signal_mask | action->mask |
                (action->flags & LINUX_SA_NODEFER ? 0 : bit));
        }
        return number;
    }
}

int darwin_guest_next_signal(LinuxSigAction *action, uint64_t *previous_mask) {
    return darwin_guest_next_signal_info(action, previous_mask, NULL);
}

static int is_translated_memory(void) {
    return task.memory->host_view != NULL || fixed_native_active();
}

static int darwin_protection(uint64_t protection) {
    int result = 0;
    if ((protection & 1) || ((protection & 4) && is_translated_memory())) result |= PROT_READ;
    if (protection & 2) result |= PROT_WRITE;
    return result;
}

static int can_protect(uint64_t protection) {
    return !(protection & 4) || is_translated_memory() || ((protection & 1) && guest_code_available());
}

enum MemoryChange { MEMORY_PROTECT, MEMORY_UNMAP, MEMORY_REPLACE, MEMORY_REPLACE_SHARED };
static int64_t change_guest_memory(uint64_t start, uint64_t size, uint64_t protection, enum MemoryChange change,
                                   int file, GuestBacking backing, uint64_t offset);

int darwin_guest_file(int fd) {
    const GuestFdResource *file = guest_fd_get(&task.files, fd);
    return file && !darwin_path_only(*file) && !darwin_event_resource(*file) && !guest_socket_resource(*file) ? (int)file->handle : -1;
}

static int64_t map_guest(const uint64_t args[6]) {
    int fd = -1;
    GuestBacking backing = {0};
    size_t mask = task.memory->page_size - 1;
    uint64_t size = args[1];
    int error = mm_prepare_map(task.memory, args[2], args[5], &size);
    if (error) return error;
    uint64_t raw_flags = args[3];
    uint64_t sharing = raw_flags & 3u;
    if (sharing != 1u && sharing != 2u) return -LINUX_EINVAL; // Must be MAP_SHARED(1) or MAP_PRIVATE(2)
    int is_shared = (sharing == 1u);
    int is_fixed = (raw_flags & 0x10u) != 0;
    int is_fixed_noreplace = (raw_flags & 0x100000u) != 0;
    int is_anon = (raw_flags & 0x20u) != 0;
    uint64_t known = 3u | 0x10u | 0x20u | 0x100u | 0x2000u | LINUX_MAP_NORESERVE | 0x8000u |
                     LINUX_MAP_STACK | 0x100000u;
    if (raw_flags & ~known) return -LINUX_EINVAL;
    if ((is_fixed || is_fixed_noreplace) && ((args[0] & mask) || !args[0])) return -LINUX_EINVAL;
    if (size > UINT64_MAX - args[0] && (is_fixed || is_fixed_noreplace)) return -LINUX_ENOMEM;
    if (!can_protect(args[2])) return -LINUX_EINVAL;

    int translated = is_translated_memory();
    int checkpoint = darwin_checkpoint_arena_active();
    if (checkpoint && (((!is_anon || is_shared) && (!darwin_session || is_anon)) ||
        ((is_fixed || is_fixed_noreplace) && !darwin_checkpoint_contains(args[0], size)))) return -LINUX_ENOTSUP;
    if (!is_anon) {
        const GuestFdResource *res = guest_fd_get(&task.files, (int)(uint32_t)args[4]);
        if (!res || darwin_path_only(*res)) return -LINUX_EBADF;
        if (darwin_event_resource(*res) || guest_socket_resource(*res) ||
            res->kind == GUEST_FILE_KERNEL || res->kind == GUEST_FILE_DIRECTORY ||
            res->kind == GUEST_FILE_PTY_MASTER || res->kind == GUEST_FILE_PTY_SLAVE)
            return -LINUX_ENODEV;
        fd = (int)res->handle;
        struct stat info;
        if (fstat(fd, &info)) return -darwin_linux_errno(errno);
        if (!S_ISREG(info.st_mode)) return -LINUX_ENODEV;
        backing = (GuestBacking){(uint32_t)info.st_dev, info.st_ino};
        int acc = fcntl(fd, F_GETFL);
        if (acc < 0) return -darwin_linux_errno(errno);
        acc &= O_ACCMODE;
        if (acc == O_WRONLY) return -LINUX_EACCES;
        if (is_shared && (args[2] & 2u) && acc == O_RDONLY) return -LINUX_EACCES;
        if (is_shared && (args[2] & 2u)) {
            uint32_t mseals = 0;
            if (memfd_get_seals(fd, &mseals, NULL, 0) == 0 && (mseals & (LINUX_F_SEAL_WRITE | LINUX_F_SEAL_FUTURE_WRITE)))
                return -LINUX_EPERM;
        }
        if (is_shared && (args[2] == 3u || args[2] == 5u) && guest_jit_backing_fd(fd))
            return guest_jit_map(task.memory, fd, args);
        if (is_fixed || is_fixed_noreplace) {
            if (is_fixed_noreplace && !mm_range_free(task.memory, args[0], size)) return -LINUX_EEXIST;
            enum MemoryChange mc = is_shared ? MEMORY_REPLACE_SHARED : MEMORY_REPLACE;
            int64_t result = change_guest_memory(args[0], size, args[2], mc, fd, backing, args[5]);
            return result ? result : (int64_t)args[0];
        }
    } else {
        if (is_fixed || is_fixed_noreplace) {
            if (is_fixed_noreplace && !mm_range_free(task.memory, args[0], size)) return -LINUX_EEXIST;
            if (((args[2] & 4u) && !translated) || guest_jit_overlaps(args[0], size)) return -LINUX_EACCES;
            enum MemoryChange mc = is_shared ? MEMORY_REPLACE_SHARED : MEMORY_REPLACE;
            int64_t result = change_guest_memory(args[0], size, args[2], mc, -1, backing, 0);
            return result ? result : (int64_t)args[0];
        }
    }

    int flags = (is_shared ? MAP_SHARED : MAP_PRIVATE) | (is_anon ? MAP_ANON : 0);
    error = mm_reserve_regions(task.memory, 1);
    if (error) return error;
    void *hint = translated && is_anon ? (void *)(uintptr_t)args[0] : NULL;
    if (checkpoint && is_shared) {
        // A desktop device can own writable mappings while attached. An
        // untracked mapping still present at freeze will reject the snapshot.
        int external = (args[2] & 2u) && memfd_get_seals(fd, NULL, NULL, 0);
        if (external && !darwin_session_in_desktop()) return -LINUX_ENOTSUP;
        if (!external) {
            error = darwin_session_track_memory(fd);
            if (error) return -darwin_linux_errno(error);
        }
    }
    void *address = checkpoint ? darwin_checkpoint_allocate_guest(task.memory, size,
                                                                 is_anon ? darwin_protection(args[2]) : PROT_NONE) :
                    mmap(hint, size, darwin_protection(args[2]), flags, fd, is_anon ? 0 : (off_t)args[5]);
    if (address == MAP_FAILED) return -darwin_linux_errno(errno);
    if (checkpoint && !is_anon && mmap(address, size, darwin_protection(args[2]), flags | MAP_FIXED, fd, args[5]) == MAP_FAILED)
        return -darwin_linux_errno(errno);
    mm_add_region(task.memory, (GuestRegion){.start = {(uintptr_t)address}, .size = size,
        .permissions = mm_perms_from_linux_prot(args[2]),
        .flags = (is_anon ? GUEST_MAP_ANONYMOUS : GUEST_MAP_FILE) | (is_shared ? GUEST_MAP_SHARED : 0),
        .backing = backing, .offset = is_anon ? 0 : args[5]});
    return (intptr_t)address;
}

static int64_t change_guest_memory(uint64_t start, uint64_t size, uint64_t protection, enum MemoryChange change,
                                   int file, GuestBacking backing, uint64_t offset) {
    if (!can_protect(protection)) return -13;
    uint64_t end = start + size;
    if (start < task.image_base + task.image_size && task.image_base < end) {
        if (change != MEMORY_PROTECT) return -22;
        if (guest_jit_active()) return -13;
    }
    int is_replace = (change == MEMORY_REPLACE || change == MEMORY_REPLACE_SHARED);
    if (is_replace) {
        if (!start) return -LINUX_EINVAL;
        if (task.memory->stack.size &&
            start < task.memory->stack.start.value + task.memory->stack.size &&
            end > task.memory->stack.start.value)
            return -LINUX_ENOMEM;
    } else if (mm_mapping_prefix(task.memory, (GuestAddress){start}, size, 0, 0) != size) {
        return -LINUX_ENOMEM;
    }
    int translated = is_translated_memory();
    for (size_t index = 0; index < task.memory->region_count; ++index) {
        GuestRegion region = task.memory->regions[index];
        if (region.start.value >= end || region.start.value + region.size <= start) continue;
        bool anonymous = (region.flags & GUEST_MAP_ANONYMOUS) != 0;
        if ((is_replace && file < 0 && !translated && !anonymous) ||
            (!translated && (region.permissions & GUEST_EXEC) && !guest_code_mapping(region)) ||
            (!translated && (protection & 4) && !anonymous)) return -LINUX_EACCES;
    }
    int error = mm_reserve_regions(task.memory, 2);
    if (error) return error;
    void *address = guest_memory_data(task.memory, start);
    if (change == MEMORY_PROTECT && task.memory->prepare_access &&
        (error = task.memory->prepare_access(task.memory, start, size))) return -darwin_linux_errno(-error);
    guest_code_invalidate(start, size);
    fixed_native_invalidate(start, size);
    int result;
    if (is_replace) {
        int mflags = MAP_FIXED | (change == MEMORY_REPLACE_SHARED ? MAP_SHARED : MAP_PRIVATE) |
                     (file < 0 ? MAP_ANON : 0);
        result = mmap(address, (size_t)size, darwin_protection(protection), mflags, file, (off_t)offset) == MAP_FAILED ? -1 : 0;
    } else if (change == MEMORY_UNMAP) {
        if (darwin_checkpoint_arena_active())
            result = mmap(address, (size_t)size, PROT_NONE, MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0) == MAP_FAILED ? -1 : 0;
        else result = munmap(address, (size_t)size);
    }
    else
        result = mprotect(address, (size_t)size, darwin_protection(protection));
    if (result) return -darwin_linux_errno(errno);
    if (task.memory->prepare_access) darwin_checkpoint_forget(start, size);
    if (is_replace) {
        if (darwin_checkpoint_arena_active()) darwin_checkpoint_extend(end);
        mm_replace_region(task.memory, (GuestRegion){.start = {start}, .size = size,
            .permissions = mm_perms_from_linux_prot(protection),
            .flags = (file < 0 ? GUEST_MAP_ANONYMOUS : GUEST_MAP_FILE) |
                     (change == MEMORY_REPLACE_SHARED ? GUEST_MAP_SHARED : 0),
            .backing = backing, .offset = offset});
    } else if (change == MEMORY_UNMAP) {
        mm_remove_range(task.memory, start, size);
    } else {
        mm_protect_range(task.memory, start, size, mm_perms_from_linux_prot(protection));
    }
    return 0;
}

static int64_t mremap_guest(const uint64_t args[6]) {
    if (darwin_checkpoint_arena_active()) return -LINUX_ENOTSUP;
    uint64_t old_addr = args[0], old_size = args[1], new_size = args[2], flags = args[3], new_addr = args[4];
    uint64_t a_old = 0, a_new = 0;
    unsigned perms = 0;
    int err = mm_validate_mremap(task.memory, old_addr, old_size, new_size, flags, new_addr,
                                 &a_old, &a_new, &perms);
    if (err) return err;
    if ((old_addr < task.image_base + task.image_size && task.image_base < old_addr + a_old) ||
        guest_jit_overlaps(old_addr, a_old))
        return -LINUX_EINVAL;

    unsigned prot = mm_linux_prot_from_perms(perms);
    if (!can_protect(prot)) return -LINUX_EACCES;
    int fixed = (flags & LINUX_MREMAP_FIXED) != 0;

    if (!fixed && a_new == a_old) return (int64_t)old_addr;

    if (!fixed && a_new < a_old) {
        int64_t uerr = change_guest_memory(old_addr + a_new, a_old - a_new, 0, MEMORY_UNMAP, -1, (GuestBacking){0}, 0);
        return uerr ? uerr : (int64_t)old_addr;
    }

    if (!fixed && a_new > a_old) {
        uint64_t tail = old_addr + a_old;
        uint64_t grow = a_new - a_old;
        if (mm_range_free(task.memory, tail, grow)) {
            int error = mm_reserve_regions(task.memory, 1);
            if (error) return error;
            void *ext = mmap((void *)(uintptr_t)tail, (size_t)grow, darwin_protection(prot),
                             MAP_ANON | MAP_PRIVATE, -1, 0);
            if (ext == (void *)(uintptr_t)tail) {
                mm_add_region(task.memory, (GuestRegion){.start = {tail}, .size = grow,
                    .permissions = mm_perms_from_linux_prot(prot), .flags = GUEST_MAP_ANONYMOUS});
                return (int64_t)old_addr;
            }
            if (ext != MAP_FAILED) munmap(ext, (size_t)grow);
        }
        if (!(flags & LINUX_MREMAP_MAYMOVE)) return -LINUX_ENOMEM;
    }

    uint64_t copy_len = a_old < a_new ? a_old : a_new;
    void *dest_ptr = MAP_FAILED;
    if (fixed) {
        if ((new_addr < task.image_base + task.image_size && task.image_base < new_addr + a_new) ||
            guest_jit_overlaps(new_addr, a_new))
            return -LINUX_EINVAL;
        if (task.memory->stack.size &&
            new_addr < task.memory->stack.start.value + task.memory->stack.size &&
            new_addr + a_new > task.memory->stack.start.value)
            return -LINUX_EINVAL;
        uint64_t end = new_addr + a_new;
        for (size_t i = 0; i < task.memory->region_count; ++i) {
            GuestRegion region = task.memory->regions[i];
            if (region.start.value < end && region.start.value + region.size > new_addr &&
                !(region.flags & GUEST_MAP_ANONYMOUS)) return -LINUX_EACCES;
        }
        int error = mm_reserve_regions(task.memory, 4);
        if (error) return error;
        guest_code_invalidate(new_addr, a_new);
        fixed_native_invalidate(new_addr, a_new);
        dest_ptr = mmap((void *)(uintptr_t)new_addr, (size_t)a_new, PROT_READ | PROT_WRITE,
                        MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0);
        if (dest_ptr == MAP_FAILED) return -darwin_linux_errno(errno);
        mm_copy_readable(task.memory, dest_ptr, old_addr, copy_len);
        if (darwin_protection(prot) != (PROT_READ | PROT_WRITE))
            mprotect(dest_ptr, (size_t)a_new, darwin_protection(prot));
        mm_replace_region(task.memory, (GuestRegion){.start = {new_addr}, .size = a_new,
            .permissions = mm_perms_from_linux_prot(prot), .flags = GUEST_MAP_ANONYMOUS});
        change_guest_memory(old_addr, a_old, 0, MEMORY_UNMAP, -1, (GuestBacking){0}, 0);
        return (int64_t)new_addr;
    }

    int error = mm_reserve_regions(task.memory, 3);
    if (error) return error;
    dest_ptr = mmap(NULL, (size_t)a_new, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (dest_ptr == MAP_FAILED) return -darwin_linux_errno(errno);
    mm_copy_readable(task.memory, dest_ptr, old_addr, copy_len);
    if (darwin_protection(prot) != (PROT_READ | PROT_WRITE) &&
        mprotect(dest_ptr, (size_t)a_new, darwin_protection(prot))) {
        int e = errno;
        munmap(dest_ptr, (size_t)a_new);
        return -darwin_linux_errno(e);
    }
    mm_add_region(task.memory, (GuestRegion){.start = {(uintptr_t)dest_ptr}, .size = a_new,
        .permissions = mm_perms_from_linux_prot(prot), .flags = GUEST_MAP_ANONYMOUS});
    change_guest_memory(old_addr, a_old, 0, MEMORY_UNMAP, -1, (GuestBacking){0}, 0);
    return (int64_t)(uintptr_t)dest_ptr;
}

static int64_t guest_madvise(uint64_t start, uint64_t size, uint64_t advice) {
    size_t mask = task.memory->page_size - 1;
    if ((start & mask) || size > SIZE_MAX - mask) return -22;
    if (advice != 4) {
        switch (advice) {
        case 0:  // MADV_NORMAL
        case 1:  // MADV_RANDOM
        case 2:  // MADV_SEQUENTIAL
        case 3:  // MADV_WILLNEED
        case 8:  // MADV_FREE
        case 10: // MADV_DONTFORK
        case 11: // MADV_DOFORK
        case 12: // MADV_MERGEABLE
        case 13: // MADV_UNMERGEABLE
        case 14: // MADV_HUGEPAGE
        case 15: // MADV_NOHUGEPAGE
        case 16: // MADV_DONTDUMP
        case 17: // MADV_DODUMP
        case 18: // MADV_WIPEONFORK
        case 19: // MADV_KEEPONFORK
            return 0;
        default:
            return -22;
        }
    }
    size = (size + mask) & ~mask;
    if (size > UINT64_MAX - start) return -22;
    if (mm_mapping_prefix(task.memory, (GuestAddress){start}, size, 0, GUEST_MAP_ANONYMOUS) != size)
        return -12;
    uint64_t end = start + size;
    for (size_t index = 0; index < task.memory->region_count; ++index) {
        GuestRegion region = task.memory->regions[index];
        uint64_t low = region.start.value, high = low + region.size;
        if (low >= end || high <= start) continue;
        uint64_t from = low > start ? low : start;
        uint64_t to = high < end ? high : end;
        unsigned read = GUEST_READ | (is_translated_memory() ? GUEST_EXEC : 0);
        int protection = (region.permissions & read ? PROT_READ : 0) |
                         (region.permissions & GUEST_WRITE ? PROT_WRITE : 0);
        // The range is private anonymous memory owned by this worker. Replace
        // it with zero-fill pages while preserving its existing access rights.
        guest_code_invalidate(from, to - from);
        fixed_native_invalidate(from, to - from);
        if (mmap(guest_memory_data(task.memory, from), to - from, protection,
                 MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0) == MAP_FAILED)
            return -darwin_linux_errno(errno);
        if (task.memory->prepare_access) darwin_checkpoint_forget(from, to - from);
    }
    return 0;
}

static int64_t guest_mincore(uint64_t start, uint64_t length, uint64_t vec_addr) {
    size_t page = task.memory->page_size;
    size_t mask = page - 1;
    if (start & mask) return -22;
    if (!length) return 0;
    if (length > SIZE_MAX - mask) return -12;
    size_t aligned = (length + mask) & ~mask;
    if (aligned > UINT64_MAX - start) return -12;
    size_t npages = aligned / page;
    if (guest_memory_access_prefix(task.memory, (GuestAddress){vec_addr}, npages, GUEST_WRITE) != npages)
        return -14;
    if (guest_memory_prefix(task.memory, (GuestAddress){start}, aligned, 0) != aligned)
        return -12;
    char *vec = guest_memory_data(task.memory, vec_addr);
    if (mincore(guest_memory_data(task.memory, start), aligned, vec) != 0)
        return -darwin_linux_errno(errno);
    for (size_t i = 0; i < npages; ++i)
        vec[i] = (char)(vec[i] & 1);
    return 0;
}

static int64_t guest_random(const uint64_t args[6]) {
    if ((args[2] & ~UINT64_C(7)) || (args[2] & 6) == 6) return -22;
    if (!args[1]) return 0;
    size_t limit = INT32_MAX & ~(task.memory->page_size - 1);
    size_t request = args[1] < limit ? (size_t)args[1] : limit;
    size_t size = guest_memory_access_prefix(task.memory, (GuestAddress){args[0]}, request, GUEST_WRITE);
    if (!size) return -14;
    arc4random_buf(guest_memory_data(task.memory, args[0]), size);
    return (int64_t)size;
}

static int sample_clock(uint32_t id, int resolution, int64_t output[2]) {
    static const clockid_t clocks[] = {
        CLOCK_REALTIME, CLOCK_UPTIME_RAW, CLOCK_PROCESS_CPUTIME_ID, CLOCK_THREAD_CPUTIME_ID,
        CLOCK_UPTIME_RAW, CLOCK_REALTIME, CLOCK_UPTIME_RAW, CLOCK_MONOTONIC,
    };
    if (id >= sizeof(clocks) / sizeof(clocks[0])) return -22;
    int coarse = id == 5 || id == 6;
    struct timespec value;
    if (coarse && resolution) {
        value = (struct timespec){.tv_nsec = 1000000};
    } else {
        int error = resolution ? clock_getres(clocks[id], &value) : clock_gettime(clocks[id], &value);
        if (error) return -darwin_linux_errno(errno);
        if (coarse) value.tv_nsec -= value.tv_nsec % 1000000;
    }
    output[0] = value.tv_sec;
    output[1] = value.tv_nsec;
    return 0;
}

static int64_t guest_nanosleep(uint64_t request, uint64_t remainder) {
    int64_t time[2];
    if (copy_guest_value(request, time, sizeof(time), 0)) return -14;
    if (time[0] < 0 || time[1] < 0 || time[1] >= 1000000000) return -22;
    struct timespec delay = {time[0], time[1]}, left = {0, 0};
    int status, error;
    for (;;) {
        guest_code_host_block();
        perf_process_unlock(task.lock);
        status = nanosleep(&delay, &left);
        error = errno;
        perf_process_lock(task.lock);
        guest_code_host_unblock();
        if (!status || error != EINTR) break;
        darwin_guest_drain_host_signals();
        uint64_t p = kernel_signal_pending_hint(&sigstate) & ~signal_mask;
        uint64_t actionable = 0;
        while (p) {
            unsigned idx = (unsigned)__builtin_ctzll(p);
            p &= p - 1;
            int s = (int)(idx + 1);
            uint64_t h = task.signals[s].handler;
            if (h == 1) continue;
            if (h == 0 && (s == 17 || s == 18 || s == 23 || s == 28)) continue;
            actionable |= UINT64_C(1) << idx;
        }
        if (actionable || fixed_native_has_thread_pending()) break;
        delay = left;
    }
    if (!status) return 0;
    if (error == EINTR && remainder) {
        int64_t output[] = {left.tv_sec, left.tv_nsec};
        if (copy_guest_value(remainder, output, sizeof(output), 1)) return -14;
    }
    return -darwin_linux_errno(error);
}

static int64_t fork_guest(void) {
    if (!task.in_instance) {
        int slot = darwin_session ? darwin_session_fork_begin() : 0;
        if (slot < 0) return slot;
        unsigned parent = darwin_session_pid();
        pid_t child = fork();
        int error = errno;
        if (darwin_session) darwin_session_fork_end(slot, child, parent);
        if (!child) {
            atomic_store_explicit(&host_pending_mask, 0, memory_order_release);
            kernel_signal_state_reset_after_fork(&sigstate);
            darwin_futex_reset_after_fork();
            darwin_fd_events_after_fork();
            kernel_sysvipc_after_fork();
        }
        return child < 0 ? -darwin_linux_errno(error) : child;
    }
    uint64_t bytes = mm_mapped_bytes(task.memory);
    JobRequest request = {.operation = JOB_FORK};
    kernel_vfs_proc_identity(&vfs, bytes, &request.identity);
    int ready[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, ready)) return -darwin_linux_errno(errno);
    pid_t child = fork();
    if (!child) {
        close(ready[1]);
        char byte;
        ssize_t result;
        do { result = read(ready[0], &byte, sizeof(byte)); } while (result < 0 && errno == EINTR);
        close(ready[0]);
        if (result != sizeof(byte)) _exit(125);
        task.proc_virtual_bytes = bytes;
        task.proc_version = 0;
        task.proc_publish_active = 0;
        atomic_store_explicit(&host_pending_mask, 0, memory_order_release);
        kernel_signal_state_reset_after_fork(&sigstate);
        darwin_futex_reset_after_fork();
        darwin_fd_events_after_fork();
        kernel_sysvipc_after_fork();
        return 0;
    }
    int error = errno;
    close(ready[0]);
    request.target = child;
    int64_t result = child < 0 ? -darwin_linux_errno(error) : job_call(request, -1, NULL);
    if (!result) {
        char byte = 0;
        ssize_t written;
        do { written = send(ready[1], &byte, sizeof(byte), MSG_NOSIGNAL); } while (written < 0 && errno == EINTR);
        if (written != sizeof(byte)) result = -darwin_linux_errno(errno);
    }
    close(ready[1]);
    if (child > 0 && result < 0)
        while (waitpid(child, NULL, 0) < 0 && errno == EINTR) {}
    return result < 0 ? result : child;
}

static int sysv_open_backing(size_t total_size) {
    int fd = -1;
    if (task.rootfs >= 0) {
        RootfsReply reply;
        if (rootfs_at(task.rootfs, ROOTFS_OPEN, ROOTFS_ROOT, "/tmp/.vmia-sysvipc",
                      ROOTFS_ROOT, "", O_RDWR | O_CREAT, 0600, &reply, &fd))
            return -darwin_linux_errno(errno);
        if (fd < 0) return -LINUX_EIO;
    } else {
        char tmpl[] = "/tmp/vmia-sysvipc.XXXXXX";
        fd = mkstemp(tmpl);
        if (fd < 0) return -darwin_linux_errno(errno);
        unlink(tmpl);
    }
    struct stat st;
    if (fstat(fd, &st) == 0 && (size_t)st.st_size < total_size) {
        if (ftruncate(fd, (off_t)total_size) < 0) {
            int e = errno;
            close(fd);
            return -darwin_linux_errno(e);
        }
    }
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
    return fd;
}

static void sysv_unlock(void) {
    guest_code_host_block();
    perf_process_unlock(task.lock);
}

static void sysv_lock(void) {
    perf_process_lock(task.lock);
    guest_code_host_unblock();
}

static int sysv_map_add(uint64_t addr, uint64_t size, unsigned perms) {
    int error = mm_reserve_regions(task.memory, 1);
    if (error) return error;
    mm_add_region(task.memory, (GuestRegion){.start = {addr}, .size = size,
        .permissions = perms, .flags = GUEST_MAP_SHARED});
    return 0;
}

static int sysv_map_remove(uint64_t addr, uint64_t size) {
    int error = mm_reserve_regions(task.memory, 2);
    if (error) return error;
    guest_code_invalidate(addr, size);
    fixed_native_invalidate(addr, size);
    mm_remove_range(task.memory, addr, size);
    return 0;
}

static int64_t guest_msync(uint64_t start, uint64_t length, uint64_t flags) {
    // Linux: MS_ASYNC=1, MS_INVALIDATE=2, MS_SYNC=4
    if ((flags & ~UINT64_C(7)) || (flags & 5u) == 5u) return -LINUX_EINVAL;
    size_t mask = task.memory->page_size - 1;
    if (start & mask) return -LINUX_EINVAL;
    if (!length) return 0;
    if (length > SIZE_MAX - mask) return -LINUX_ENOMEM;
    size_t aligned = (length + mask) & ~mask;
    if (aligned > UINT64_MAX - start) return -LINUX_ENOMEM;
    if (guest_memory_prefix(task.memory, (GuestAddress){start}, aligned, 0) != aligned)
        return -LINUX_ENOMEM;
    int dflags = ((flags & 1u) ? MS_ASYNC : 0) |
                 ((flags & 2u) ? MS_INVALIDATE : 0) |
                 ((flags & 4u) ? MS_SYNC : 0);
    if (!dflags) return 0;
    return msync(guest_memory_data(task.memory, start), aligned, dflags) ? -darwin_linux_errno(errno) : 0;
}

static int64_t guest_clock_nanosleep(uint64_t clk, uint64_t flags, uint64_t request, uint64_t remainder) {
    if (clk != 0 && clk != 1 && clk != 7) return -LINUX_EINVAL; // REALTIME(0), MONOTONIC(1), BOOTTIME(7)
    if (flags & ~UINT64_C(1)) return -LINUX_EINVAL; // TIMER_ABSTIME(1)
    if (!(flags & 1u)) return guest_nanosleep(request, remainder);
    int64_t req[2];
    if (copy_guest_value(request, req, sizeof(req), 0)) return -LINUX_EFAULT;
    if (req[0] < 0 || req[1] < 0 || req[1] >= 1000000000) return -LINUX_EINVAL;
    int64_t now[2];
    int err = sample_clock((uint32_t)clk, 0, now);
    if (err) return err;
    int64_t ds = req[0] - now[0];
    int64_t dn = req[1] - now[1];
    if (dn < 0) { --ds; dn += 1000000000; }
    if (ds < 0 || (ds == 0 && dn <= 0)) return 0;
    struct timespec delay = {(time_t)ds, (long)dn}, left = {0, 0};
    int status, syserr;
    for (;;) {
        guest_code_host_block();
        perf_process_unlock(task.lock);
        status = nanosleep(&delay, &left);
        syserr = errno;
        perf_process_lock(task.lock);
        guest_code_host_unblock();
        if (!status || syserr != EINTR) break;
        darwin_guest_drain_host_signals();
        uint64_t p = kernel_signal_pending_hint(&sigstate) & ~signal_mask;
        uint64_t actionable = 0;
        while (p) {
            unsigned idx = (unsigned)__builtin_ctzll(p);
            p &= p - 1;
            int s = (int)(idx + 1);
            uint64_t h = task.signals[s].handler;
            if (h == 1) continue;
            if (h == 0 && (s == 17 || s == 18 || s == 23 || s == 28)) continue;
            actionable |= UINT64_C(1) << idx;
        }
        if (actionable || fixed_native_has_thread_pending()) break;
        delay = left;
    }
    return !status ? 0 : -darwin_linux_errno(syserr);
}

static int64_t guest_getrusage(int32_t who, uint64_t addr) {
    int dwho;
    if (who == 0) dwho = RUSAGE_SELF;
    else if (who == -1) dwho = RUSAGE_CHILDREN;
    else if (who == 1) dwho = RUSAGE_SELF; // RUSAGE_THREAD approximated by RUSAGE_SELF on Darwin
    else return -LINUX_EINVAL;
    struct rusage ru;
    memset(&ru, 0, sizeof(ru));
    if (getrusage(dwho, &ru) < 0) return -darwin_linux_errno(errno);
    int64_t lru[18] = {
        ru.ru_utime.tv_sec, ru.ru_utime.tv_usec,
        ru.ru_stime.tv_sec, ru.ru_stime.tv_usec,
        ru.ru_maxrss / 1024, ru.ru_ixrss, ru.ru_idrss, ru.ru_isrss,
        ru.ru_minflt, ru.ru_majflt, ru.ru_nswap,
        ru.ru_inblock, ru.ru_oublock, ru.ru_msgsnd, ru.ru_msgrcv,
        ru.ru_nsignals, ru.ru_nvcsw, ru.ru_nivcsw,
    };
    return copy_guest_value(addr, lru, sizeof(lru), 1);
}

static int64_t guest_capget(uint64_t hdr_addr, uint64_t data_addr) {
    enum { CAP_V1 = 0x19980330u, CAP_V2 = 0x20071026u, CAP_V3 = 0x20080522u };
    struct { uint32_t version; int32_t pid; } hdr;
    if (copy_guest_value(hdr_addr, &hdr, sizeof(hdr), 0)) return -LINUX_EFAULT;
    if (!data_addr) {
        if (hdr.version != CAP_V1 && hdr.version != CAP_V2 && hdr.version != CAP_V3) {
            hdr.version = CAP_V3;
            if (copy_guest_value(hdr_addr, &hdr, sizeof(hdr), 1)) return -LINUX_EFAULT;
        }
        return 0;
    }
    int words = 0;
    if (hdr.version == CAP_V1) words = 1;
    else if (hdr.version == CAP_V2 || hdr.version == CAP_V3) words = 2;
    else {
        hdr.version = CAP_V3;
        (void)copy_guest_value(hdr_addr, &hdr, sizeof(hdr), 1);
        return -LINUX_EINVAL;
    }
    if (hdr.pid < 0) return -LINUX_EINVAL;
    if (hdr.pid != 0 && hdr.pid != getpid()) {
        if (kill((pid_t)hdr.pid, 0) < 0) return -LINUX_ESRCH;
    }
    struct { uint32_t effective, permitted, inheritable; } data[2];
    memset(data, 0, sizeof(data));
    data[0].effective   = (uint32_t)(task.cap_effective & 0xffffffffu);
    data[0].permitted   = (uint32_t)(task.cap_permitted & 0xffffffffu);
    data[0].inheritable = (uint32_t)(task.cap_inheritable & 0xffffffffu);
    data[1].effective   = (uint32_t)(task.cap_effective >> 32);
    data[1].permitted   = (uint32_t)(task.cap_permitted >> 32);
    data[1].inheritable = (uint32_t)(task.cap_inheritable >> 32);
    return copy_guest_value(data_addr, data, (size_t)words * sizeof(data[0]), 1);
}

static int64_t guest_capset(uint64_t hdr_addr, uint64_t data_addr) {
    enum { CAP_V1 = 0x19980330u, CAP_V2 = 0x20071026u, CAP_V3 = 0x20080522u };
    struct { uint32_t version; int32_t pid; } hdr;
    if (copy_guest_value(hdr_addr, &hdr, sizeof(hdr), 0)) return -LINUX_EFAULT;
    int words = 0;
    if (hdr.version == CAP_V1) words = 1;
    else if (hdr.version == CAP_V2 || hdr.version == CAP_V3) words = 2;
    else {
        hdr.version = CAP_V3;
        (void)copy_guest_value(hdr_addr, &hdr, sizeof(hdr), 1);
        return -LINUX_EINVAL;
    }
    if (hdr.pid != 0 && hdr.pid != getpid()) return -LINUX_EPERM;
    struct { uint32_t effective, permitted, inheritable; } data[2];
    memset(data, 0, sizeof(data));
    if (copy_guest_value(data_addr, data, (size_t)words * sizeof(data[0]), 0)) return -LINUX_EFAULT;
    uint64_t eff = (uint64_t)data[0].effective | ((uint64_t)data[1].effective << 32);
    uint64_t prm = (uint64_t)data[0].permitted | ((uint64_t)data[1].permitted << 32);
    uint64_t inh = (uint64_t)data[0].inheritable | ((uint64_t)data[1].inheritable << 32);
    // Cannot add bits to permitted beyond current permitted, nor effective beyond new permitted.
    if ((prm & ~task.cap_permitted) || (eff & ~prm)) return -LINUX_EPERM;
    task.cap_effective = eff;
    task.cap_permitted = prm;
    task.cap_inheritable = inh;
    return 0;
}

static int64_t operation(GuestOperation op, const uint64_t args[6]) {
    if (op == GUEST_SENDMSG || op == GUEST_RECVMSG) {
        const GuestFdResource *resource = guest_fd_get(&task.files, (int)(uint32_t)args[0]);
        if (resource && guest_socket_is_local(*resource)) return darwin_unix_message(&sockets, op, args);
    }
    if (op >= GUEST_SOCKET && op <= GUEST_RECVMSG) return guest_socket_operation(&sockets, op, args);
    int fd = (int)(uint32_t)args[0];
    switch (op) {
    case GUEST_TIMERFD_CREATE: return darwin_timerfd_create(args[0], args[1]);
    case GUEST_TIMERFD_SET: return darwin_timerfd_set(fd, args[1], args[2], args[3]);
    case GUEST_TIMERFD_GET: return darwin_timerfd_get(fd, args[1]);
    case GUEST_GETRANDOM: return guest_random(args);
    case GUEST_CLOCK_GETTIME: case GUEST_CLOCK_GETRES: case GUEST_GETTIMEOFDAY:
        return linux_clock_operation(task.memory, op, args, sample_clock);
    case GUEST_NANOSLEEP: return guest_nanosleep(args[0], args[1]);
    case GUEST_CLOCK_NANOSLEEP: return guest_clock_nanosleep(args[0], args[1], args[2], args[3]);
    case GUEST_MSYNC: return guest_msync(args[0], args[1], args[2]);
    case GUEST_GETRUSAGE: return guest_getrusage((int32_t)args[0], args[1]);
    case GUEST_CAPGET: return guest_capget(args[0], args[1]);
    case GUEST_CAPSET: return guest_capset(args[0], args[1]);
    case GUEST_FUTEX: return darwin_futex(task.memory, task.lock, args);
    case GUEST_YIELD:
        guest_code_host_block();
        perf_process_unlock(task.lock);
        sched_yield();
        perf_process_lock(task.lock);
        guest_code_host_unblock();
        return 0;
    case GUEST_PIPE: return pipe_guest(args[0], args[1]);
    case GUEST_OPENAT: return open_guest(fd, args[1], args[2], (mode_t)args[3]);
    case GUEST_UMASK: {
        mode_t previous = task.file_mask;
        task.file_mask = (mode_t)(args[0] & 0777);
        return previous;
    }
    case GUEST_MKDIRAT:
        return mutate_guest(ROOTFS_MKDIR, fd, args[1], (mode_t)args[2] & ~task.file_mask, 0, 0);
    case GUEST_MKNODAT: {
        mode_t mode = (mode_t)args[2];
        if ((mode & S_IFMT) == S_IFIFO)
            return mutate_guest(ROOTFS_MKFIFO, fd, args[1], (mode & 0777) & ~task.file_mask, 0, 0);
        return -LINUX_EPERM;
    }
    case GUEST_UNLINKAT:
        if (args[2] && args[2] != LINUX_AT_REMOVEDIR) return -22;
        return mutate_guest(args[2] ? ROOTFS_RMDIR : ROOTFS_UNLINK, fd, args[1], 0, 0, 0);
    case GUEST_RENAMEAT:
        if (!kernel_vfs_valid_rename_flags(args[4])) return -LINUX_EINVAL;
        return mutate_guest(ROOTFS_RENAME, fd, args[1], (mode_t)args[4], (int)args[2], args[3]);
    case GUEST_LINKAT:
        if (args[4] & ~((uint64_t)KERNEL_AT_SYMLINK_FOLLOW)) return -LINUX_EINVAL;
        return mutate_guest(ROOTFS_LINK, fd, args[1], (mode_t)args[4], (int)args[2], args[3]);
    case GUEST_SYMLINKAT:
        return mutate_guest(ROOTFS_SYMLINK, (int)args[1], args[2], 0, 0, args[0]);
    case GUEST_READLINKAT: return readlink_guest(fd, args[1], args[2], args[3]);
    case GUEST_FCHMOD: return chmod_guest_fd(fd, (mode_t)args[1]);
    case GUEST_FCHMODAT:
        return mutate_guest(ROOTFS_CHMOD, fd, args[1], (mode_t)args[2], 0, 0);
    case GUEST_UTIMENSAT: return set_guest_times(fd, args[1], args[2], args[3]);
    case GUEST_FSYNC: {
        const GuestFdResource *resource = guest_fd_get(&task.files, fd);
        if (!resource || darwin_path_only(*resource)) return -9;
        if (resource->kind != GUEST_FILE_NATIVE && resource->kind != GUEST_FILE_DIRECTORY) return -22;
        // Keep the host descriptor alive if another guest thread closes or reuses fd.
        GuestFileDescription *file = guest_fd_acquire(&task.files, fd);
        int native = (int)resource->handle;
        unlock_for_io();
        uint64_t start = file_io_start();
        int result = fsync(native);
        int error = errno;
        trace_file_io("fsync", start);
        relock_after_io();
        guest_file_release(file);
        return result ? -darwin_linux_errno(error) : 0;
    }
    case GUEST_FSTAT: return stat_guest_fd(fd, args[1]);
    case GUEST_STATAT: return stat_guest_path(fd, args[1], args[2], args[3]);
    case GUEST_STATX: return statx_guest(fd, args[1], args[2], args[3], args[4]);
    case GUEST_STATFS: return statfs_guest_path(args[0], args[1]);
    case GUEST_FSTATFS: return statfs_guest_fd(fd, args[1]);
    case GUEST_PREAD: return pread_pwrite_guest(fd, args[1], (size_t)args[2], (int64_t)args[3], 0);
    case GUEST_PWRITE: return pread_pwrite_guest(fd, args[1], (size_t)args[2], (int64_t)args[3], 1);
    case GUEST_ACCESSAT: return access_guest_path(fd, args[1], args[2], args[3]);
    case GUEST_CHDIR: return args[0] ? chdir_guest(-1, args[0]) : -14;
    case GUEST_FCHDIR: return chdir_guest(fd, 0);
    case GUEST_GETCWD: return getcwd_guest(args[0], args[1]);
    case GUEST_GETDENTS: return getdents_guest(fd, args[1], args[2]);
    case GUEST_LSEEK: {
        const GuestFdResource *resource = guest_fd_get(&task.files, fd);
        if (!resource || darwin_path_only(*resource)) return -LINUX_EBADF;
        if (args[2] > 2) return -LINUX_EINVAL;
        if (resource->kind == GUEST_FILE_KERNEL && resource->ops)
            return resource->ops->lseek ? resource->ops->lseek(resource->metadata, (int64_t)args[1], (int)args[2]) : -LINUX_ESPIPE;
        if (guest_socket_resource(*resource)) return -LINUX_ESPIPE;
        if (darwin_event_resource(*resource)) return 0; // Linux anonymous event inodes use noop_llseek.
        int native = resource->kind == GUEST_FILE_DIRECTORY ? directory_listing(resource) : (int)resource->handle;
        if (native < 0) return native;
        off_t result = lseek(native, (off_t)args[1], (int)args[2]);
        return result < 0 ? -darwin_linux_errno(errno) : result;
    }
    case GUEST_FCNTL: return fcntl_guest(fd, args[1], args[2]);
    case GUEST_IOCTL: return guest_ioctl(fd, args[1], args[2]);
    case GUEST_MMAP: case GUEST_MUNMAP: case GUEST_MREMAP: {
        int64_t result;
        if (op == GUEST_MMAP) result = map_guest(args);
        else if (op == GUEST_MREMAP) result = mremap_guest(args);
        else {
            uint64_t size = args[1];
            result = mm_prepare_unmap(task.memory, args[0], &size);
            if (!result)
                result = guest_jit_overlaps(args[0], size) ? guest_jit_unmap(task.memory, args[0], args[1]) :
                         change_guest_memory(args[0], size, 0, MEMORY_UNMAP, -1, (GuestBacking){0}, 0);
        }
        if (result >= 0) darwin_guest_proc_memory_changed();
        return result;
    }
    case GUEST_MADVISE: return guest_madvise(args[0], args[1], args[2]);
    case GUEST_MINCORE: return guest_mincore(args[0], args[1], args[2]);
    case GUEST_MPROTECT: {
        uint64_t size = args[1];
        int error = mm_prepare_protect(task.memory, args[0], args[2], &size);
        if (error || !size) return error;
        if (guest_jit_overlaps(args[0], size)) return -LINUX_EACCES;
        return change_guest_memory(args[0], size, args[2], MEMORY_PROTECT, -1, (GuestBacking){0}, 0);
    }
    case GUEST_MEMFD_CREATE: {
        int r = guest_jit_memfd(&task.files, task.memory, task.broker, args[0], args[1]);
        return r != -LINUX_ENOSYS ? r : memfd_create_guest(args[0], args[1]);
    }
    case GUEST_FALLOCATE: {
        int mode = (int)(uint32_t)args[1];
        int64_t off = (int64_t)args[2];
        int64_t len = (int64_t)args[3];
        if (off < 0 || len <= 0 || off > INT64_MAX - len) return -LINUX_EINVAL;
        if (mode != 0 && mode != 1) return -LINUX_EOPNOTSUPP;
        const GuestFdResource *resource = guest_fd_get(&task.files, fd);
        if (!resource || darwin_path_only(*resource)) return -LINUX_EBADF;
        if (resource->kind == GUEST_FILE_DIRECTORY) return -LINUX_EISDIR;
        if (resource->kind == GUEST_FILE_KERNEL && resource->ops && resource->ops->ftruncate) {
            KernelStat ks;
            if (resource->ops->stat && resource->ops->stat(resource->metadata, &ks) == 0 &&
                mode == 0 && off + len > ks.size)
                return resource->ops->ftruncate(resource->metadata, off + len);
            return 0;
        }
        int native = darwin_guest_file(fd);
        if (native < 0) return -LINUX_ENODEV;
        struct stat st;
        if (fstat(native, &st) < 0) return -darwin_linux_errno(errno);
        if (S_ISFIFO(st.st_mode)) return -LINUX_ESPIPE;
        if (S_ISDIR(st.st_mode)) return -LINUX_EISDIR;
        if (!S_ISREG(st.st_mode)) return -LINUX_ENODEV;
        int acc = fcntl(native, F_GETFL);
        if (acc < 0 || (acc & O_ACCMODE) == O_RDONLY) return -LINUX_EBADF;
        uint32_t mseals = 0;
        if (memfd_get_seals(native, &mseals, NULL, 0) == 0) {
            if (mseals & LINUX_F_SEAL_WRITE) return -LINUX_EPERM;
            if (mode == 0 && (mseals & LINUX_F_SEAL_GROW) && (off_t)(off + len) > st.st_size)
                return -LINUX_EPERM;
        }
        if (mode == 0 && (off_t)(off + len) > st.st_size) {
            if (ftruncate(native, (off_t)(off + len)) < 0) return -darwin_linux_errno(errno);
        } else if (mode == 1) {
            (void)futimens(native, NULL);
        }
        return 0;
    }
    case GUEST_FTRUNCATE: {
        const GuestFdResource *resource = guest_fd_get(&task.files, fd);
        if (!resource || darwin_path_only(*resource)) return -LINUX_EBADF;
        if (resource->kind == GUEST_FILE_KERNEL && resource->ops && resource->ops->ftruncate)
            return resource->ops->ftruncate(resource->metadata, (int64_t)args[1]);
        int native = darwin_guest_file(fd);
        if (native < 0) return -LINUX_EBADF;
        int64_t jres = guest_jit_truncate(native, args[1]);
        if (jres != -LINUX_ENOSYS) return jres;
        if ((int64_t)args[1] < 0) return -LINUX_EINVAL;
        uint32_t mseals = 0;
        if (memfd_get_seals(native, &mseals, NULL, 0) == 0) {
            struct stat st;
            if (fstat(native, &st) == 0) {
                off_t nsz = (off_t)args[1];
                if (mseals & LINUX_F_SEAL_WRITE) return -LINUX_EPERM;
                if ((mseals & LINUX_F_SEAL_SHRINK) && nsz < st.st_size) return -LINUX_EPERM;
                if ((mseals & LINUX_F_SEAL_GROW) && nsz > st.st_size) return -LINUX_EPERM;
            }
        }
        return ftruncate(native, (off_t)args[1]) ? -darwin_linux_errno(errno) : 0;
    }
    case GUEST_FLOCK: {
        int native = darwin_guest_file(fd);
        if (native < 0) return -9;
        int op = (int)(uint32_t)args[1];
        if (op & ~(LOCK_SH | LOCK_EX | LOCK_NB | LOCK_UN)) return -22;
        return flock(native, op) ? -darwin_linux_errno(errno) : 0;
    }
    case GUEST_GETPID: return darwin_session_pid();
    case GUEST_GETPPID:
        if (darwin_session) return darwin_session_parent();
        if (!task.in_instance) return getpid() == task.initial_pid ? 1 : getppid();
        return job_call((JobRequest){.operation = JOB_GET_PARENT}, -1, NULL);
    case GUEST_SETPGID: case GUEST_GETPGID: case GUEST_GETSID: case GUEST_SETSID: {
        if (!task.in_instance) return -38;
        enum GuestJobOperation operation = op == GUEST_SETPGID ? JOB_SET_GROUP :
            op == GUEST_GETPGID ? JOB_GET_GROUP : op == GUEST_GETSID ? JOB_GET_SESSION : JOB_SET_SESSION;
        return job_call((JobRequest){.operation = operation, .target = fd, .argument = (int32_t)args[1]}, -1, NULL);
    }
    case GUEST_BRK: return (int64_t)task.brk;
    case GUEST_FORK: {
        int fork_like = (args[0] == 17 && !args[1]) || args[0] == 0x4111 || args[0] == 0x4011;
        if (!fork_like) return -38; // fork or musl posix_spawn vfork-clone with SIGCHLD
        return fork_guest();
    }
    case GUEST_EXECVE: return exec_guest(args);
    case GUEST_WAIT: return wait_guest(fd, args[1], args[2], args[3]);
    case GUEST_SIGACTION: return guest_sigaction(args[0], args[1], args[2], args[3]);
    case GUEST_SIGMASK: return guest_sigmask(args[0], args[1], args[2], args[3]);
    case GUEST_SIGPENDING: {
        if (args[1] != sizeof(uint64_t)) return -LINUX_EINVAL;
        uint64_t p = darwin_guest_pending_signals() & signal_mask;
        return copy_guest_value(args[0], &p, sizeof(p), 1);
    }
    case GUEST_ITIMER: {
        int is_set = (int)args[0];
        int which = (int)(int32_t)args[1];
        if (which < 0 || which > 2) return -LINUX_EINVAL;
        int dwhich = which == 0 ? ITIMER_REAL : (which == 1 ? ITIMER_VIRTUAL : ITIMER_PROF);
        struct itimerval cur = {0}, next = {0};
        if (is_set) {
            int64_t in[4] = {0};
            if (args[2] && copy_guest_value(args[2], in, sizeof(in), 0)) return -LINUX_EFAULT;
            if (in[0] < 0 || in[1] < 0 || in[1] >= 1000000 || in[2] < 0 || in[3] < 0 || in[3] >= 1000000)
                return -LINUX_EINVAL;
            next.it_interval.tv_sec = (time_t)in[0];
            next.it_interval.tv_usec = (suseconds_t)in[1];
            next.it_value.tv_sec = (time_t)in[2];
            next.it_value.tv_usec = (suseconds_t)in[3];
            if (setitimer(dwhich, &next, args[3] ? &cur : NULL) < 0)
                return -darwin_linux_errno(errno);
            if (args[3]) {
                int64_t out[4] = {cur.it_interval.tv_sec, cur.it_interval.tv_usec,
                                  cur.it_value.tv_sec, cur.it_value.tv_usec};
                if (copy_guest_value(args[3], out, sizeof(out), 1)) return -LINUX_EFAULT;
            }
            return 0;
        } else {
            if (getitimer(dwhich, &cur) < 0) return -darwin_linux_errno(errno);
            int64_t out[4] = {cur.it_interval.tv_sec, cur.it_interval.tv_usec,
                              cur.it_value.tv_sec, cur.it_value.tv_usec};
            return copy_guest_value(args[2], out, sizeof(out), 1);
        }
    }
    case GUEST_RLIMIT: {
        int32_t pid = (int32_t)args[0];
        uint32_t res = (uint32_t)args[1];
        if (pid && pid != getpid()) return -LINUX_EPERM;
        if (res >= 16) return -LINUX_EINVAL;
        if (args[3]) {
            if (copy_guest_value(args[3], task.rlimits[res], sizeof(task.rlimits[res]), 1))
                return -LINUX_EFAULT;
        }
        if (args[2]) {
            uint64_t lim[2];
            if (copy_guest_value(args[2], lim, sizeof(lim), 0)) return -LINUX_EFAULT;
            if (lim[0] > lim[1]) return -LINUX_EINVAL;
            if (lim[1] > task.rlimits[res][1] && guest_effective_uid() != 0u) return -LINUX_EPERM;
            task.rlimits[res][0] = lim[0];
            task.rlimits[res][1] = lim[1];
            if (res == 7) { // RLIMIT_NOFILE
                int cap = lim[0] >= GUEST_FD_LIMIT ? GUEST_FD_LIMIT : (int)lim[0];
                guest_fd_set_limit(&task.files, cap);
            }
        }
        return 0;
    }
    case GUEST_SIGNALFD:
        return kernel_signalfd_op(&task.files, &sigstate, (int)(int32_t)args[0], args[1], (unsigned)args[2]);
    case GUEST_KILL: {
        int32_t target = (int32_t)args[0];
        int32_t sig = (int32_t)args[1];
        uint64_t kind = args[2]; // 0 = kill, 1 = tkill, 2 = tgkill
        if (sig < 0 || sig > 64) return -LINUX_EINVAL;
        if (kind == 1 || kind == 2) {
            if (kind == 2 && target != getpid()) return -LINUX_ESRCH;
            if (!sig) return 0;
            return darwin_guest_queue_self_signal(getpid(), sig);
        }
        if (target == 0 || target == getpid()) {
            return darwin_guest_queue_self_signal(getpid(), sig);
        }
        if (target < 0) return -LINUX_ESRCH;
        int dsig = sig ? darwin_linux_to_darwin_sig(sig) : 0;
        if (sig > 31) return 0;
        return kill((pid_t)target, dsig) ? -darwin_linux_errno(errno) : 0;
    }
    case GUEST_SYSV_IPC: {
        KernelSysvIpcHost shost = {
            .memory = task.memory,
            .open_backing = sysv_open_backing,
            .unlock = sysv_unlock,
            .lock = sysv_lock,
            .map_add = sysv_map_add,
            .map_remove = sysv_map_remove,
        };
        int64_t result = kernel_sysvipc_op(&shost, args[0], args + 1);
        if (result >= 0) darwin_guest_proc_memory_changed();
        return result;
    }
    default: return -38;
    }
}

static uint64_t exchange_signal_mask(uint64_t mask) {
    uint64_t previous = darwin_guest_signal_mask();
    darwin_guest_inherit_signal_mask(mask);
    return previous;
}

const GuestHost darwin_guest_host = {
    .files = &task.files, .rw = rw, .writev = write_vectors, .readv = read_vectors,
    .operation = operation, .events = &darwin_fd_events, .exchange_signal_mask = exchange_signal_mask,
};

// The Linux worker's instance broker (broker.h): the broker process, and a member's side of it.

#include "broker.h"
#include "host/linux/cloudfs.h"
#include "host_process.h"
#include "spawn_limit.h"
#include "syscall_filter.h"
#include "core/instance/broker.h"
#include "core/instance/broker_role.h"
#include "host/posix/errno_map.h"
#include "host/posix/host_net_offline.h"
#include "host/posix/cache_directory.h"
#include "host/posix/serial.h"
#include "../posix/direct_channel.h"
#include "../posix/ipc.h"
#include "../posix/dialer_host.h"
#include "core/net/dialer.h"
#include "core/net/socket_state.h"
#include "personality/darwin/shared.h"

#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/eventfd.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef SYS_pidfd_send_signal
#define SYS_pidfd_send_signal 424
#endif
#ifndef SYS_pidfd_open
#define SYS_pidfd_open 434
#endif
#ifndef SYS_pidfd_getfd
#define SYS_pidfd_getfd 438
#endif

enum { EXIT_BROKER_FAILURE = 125, ANCESTRY_LIMIT = 4096 };

// The channel: the broker's end in the broker, the members' end in every member.
static int channel = -1;
// The watch: a pipe that nobody writes, its write end in the broker only, its read end in every
// member (linux_broker_watch).
static int watch = -1;
// The control channel's commands on their way from the broker to the first process: its end in
// each of the two, or -1 in an instance without a name.
static int control_pair = -1;

int linux_broker_control(void) { return control_pair; }

void linux_broker_control_discard(void) {
    if (control_pair >= 0) close(control_pair);
    control_pair = -1;
}

static _Noreturn void fail(const char *message) {
    fprintf(stderr, "vmia: broker: %s: %s\n", message, strerror(errno));
    _exit(EXIT_BROKER_FAILURE);
}

static int linux_error(int error) { return error > 0 ? -error : -LINUX_EIO; }

// ---- A member's side ----------------------------------------------------------------------------

// Where the host cannot reopen the watch (no /proc): a thread that waits for the hangup.
static void *watch_broker(void *argument) {
    (void)argument;
    struct pollfd broker = {.fd = watch};
    while (poll(&broker, 1, -1) < 0 && errno == EINTR) {}
    // The broker is gone, and with it the instance.
    _exit(137);
    return NULL;
}

static void watch_on_thread(void) {
    sigset_t all, previous;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &previous);
    pthread_attr_t attributes;
    pthread_t thread;
    int error = pthread_attr_init(&attributes);
    if (!error) {
        pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
        pthread_attr_setstacksize(&attributes, 64 << 10);
        error = pthread_create(&thread, &attributes, watch_broker, NULL);
        pthread_attr_destroy(&attributes);
    }
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    if (error) {
        linux_spawn_limit_report(error);
        errno = error;
        fail("cannot watch the broker");
    }
}

// On Linux < 5.8, fs/pipe.c pipe_release() fires kill_fasync(&pipe->fasync_readers) even when
// another reader closes its fd while writers > 0, which would SIGKILL every peer worker when any
// child exits. Fall back to watch_on_thread() (poll POLLHUP) on kernels older than 5.8.
static int pipe_fasync_safe(void) {
    if (linux_broker_is_caged()) return 0; // caged worker has no open() for /proc/self/fd
    struct utsname u;
    if (uname(&u) != 0) return 0;
    unsigned maj = 0, min = 0;
    if (sscanf(u.release, "%u.%u", &maj, &min) < 2) return 0;
    return maj > 5 || (maj == 5 && min >= 8);
}

// The host kernel itself ends the member: the watch's read end signals its owner when the last
// write end closes (O_ASYNC), and the signal it sends is SIGKILL (F_SETSIG). The owner belongs to
// the open file description, which a fork child shares with its parent, so each member opens one
// of its own, through /proc. No thread waits, so a fork child has nothing to start again.
void linux_broker_watch(void) {
    if (watch < 0) return; // the in-process broker: nothing outlives this host process
    if (!pipe_fasync_safe()) {
        watch_on_thread();
        return;
    }
    char path[64];
    snprintf(path, sizeof(path), "/proc/self/fd/%d", watch);
    int own = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (own < 0 || dup3(own, watch, O_CLOEXEC) < 0 || fcntl(watch, F_SETSIG, SIGKILL) ||
        fcntl(watch, F_SETOWN, getpid()) || fcntl(watch, F_SETFL, O_NONBLOCK | O_ASYNC)) {
        if (own >= 0) close(own);
        watch_on_thread();
        return;
    }
    close(own);
    // The broker may have gone before the watch was armed.
    struct pollfd broker = {.fd = watch};
    if (poll(&broker, 1, 0) > 0) _exit(137);
}

// Every request of a member waits for the broker's one thread, which between two requests reaps
// the instance's dead, and waits there for the lock words of what they held. A thread that asked
// with such a word held would wait for the broker while the broker waited for it: nobody asks
// with one (core/instance/process_table.h, kernel_ptable_may_ask_broker; refactor/13-broker.md,
// section 3.1). Asserted at every request, whether or not a process is ending just then, so that
// a path that would hang once in a great while fails the first time a build that keeps its
// assertions runs it (check K's workers; zig cc drops them from an optimized build).
static void asking(void) { assert(kernel_ptable_may_ask_broker()); }

// One request with at most one descriptor each way: 0, or a negative Linux errno.
static int call(unsigned operation, int64_t handle, uint64_t reserved, int send_fd, int64_t *value, int *file) {
    KernelBrokerRequest request = kernel_broker_request(operation, getpid(), handle);
    request.reserved = reserved;
    KernelBrokerReply reply;
    *file = -1;
    asking();
    if (channel < 0 ||
        ipc_call_fds(channel, &request, sizeof(request), &send_fd, send_fd >= 0 ? 1 : 0, &reply, sizeof(reply), file))
        return -LINUX_EIO;
    if (reply.error && *file >= 0) {
        close(*file);
        *file = -1;
    }
    if (value) *value = reply.handle;
    return reply.error;
}

int linux_broker_dial(Instance *instance, KernelObjectId description, uint32_t serial, unsigned command, unsigned family,
                      const KernelNetEndpoint *destination) {
    (void)instance;
    unsigned char message[sizeof(KernelBrokerRequest) + sizeof(KernelDialRequest)];
    size_t size;
    kernel_dial_request(description, serial, command, family, destination, getpid(), message, &size);
    KernelBrokerReply reply;
    int file = -1;
    asking();
    if (channel < 0 || ipc_call_fds(channel, message, size, NULL, 0, &reply, sizeof(reply), &file)) return -LINUX_EIO;
    if (file >= 0) close(file);
    return reply.error;
}

// The descriptor itself travels with the request: the broker keeps the same open file description.
int linux_broker_hold(Instance *instance, int64_t handle, int64_t *id) {
    (void)instance;
    int file;
    int error = call(KERNEL_BROKER_HOLD, handle, 0, (int)handle, id, &file);
    if (file >= 0) close(file);
    return error;
}

int linux_broker_fetch(Instance *instance, int64_t id, int release, int64_t *out) {
    (void)instance;
    int file;
    int error = call(KERNEL_BROKER_FETCH, id, release ? KERNEL_BROKER_FETCH_RELEASE : 0, -1, NULL, &file);
    if (!error && file < 0) error = -LINUX_EIO;
    *out = error ? -1 : file;
    return error;
}

int linux_broker_release(Instance *instance, int64_t id) {
    (void)instance;
    int file;
    int error = call(KERNEL_BROKER_RELEASE, id, 0, -1, NULL, &file);
    if (file >= 0) close(file);
    return error;
}

int linux_broker_pin_socket(Instance *instance, KernelObjectId description, uintptr_t socket) {
    (void)instance;
    int file;
    int error = call(KERNEL_BROKER_PIN_SOCKET, kernel_broker_socket_key(description), 0, (int)socket, NULL, &file);
    if (file >= 0) close(file);
    return error;
}

int linux_broker_export_socket(Instance *instance, KernelObjectId description, uintptr_t socket) {
    (void)instance;
    // A socket of an instance with no network is no descriptor: it stays in its process.
    if (posix_host_net_is_offline(socket)) return -LINUX_EOPNOTSUPP;
    int file;
    int error = call(KERNEL_BROKER_EXPORT_SOCKET, kernel_broker_socket_key(description), 0, (int)socket, NULL, &file);
    if (file >= 0) close(file);
    return error;
}

int linux_broker_fetch_socket(Instance *instance, KernelObjectId description, uintptr_t *socket) {
    (void)instance;
    int file;
    int error = call(KERNEL_BROKER_FETCH_SOCKET, kernel_broker_socket_key(description), 0, -1, NULL, &file);
    if (!error && file < 0) error = -LINUX_EIO;
    *socket = error ? (uintptr_t)-1 : (uintptr_t)file;
    return error;
}

void linux_broker_reap_sockets(Instance *instance) {
    (void)instance;
    int file;
    call(KERNEL_BROKER_REAP_SOCKETS, 0, 0, -1, NULL, &file);
    if (file >= 0) close(file);
}

int linux_broker_import(Instance *instance, int32_t from, int64_t handle, int64_t *out) {
    *out = -1;
    int64_t source;
    int error = kernel_instance_process_host(instance, from, &source);
    if (error) return error;
    KernelBrokerRequest request = kernel_broker_request(KERNEL_BROKER_IMPORT, source, handle);
    KernelBrokerReply reply;
    int file;
    asking();
    if (channel < 0 || ipc_call_fds(channel, &request, sizeof(request), NULL, 0, &reply, sizeof(reply), &file))
        return -LINUX_EIO;
    if (reply.error) {
        if (file >= 0) close(file);
        return reply.error;
    }
    if (file < 0) return -LINUX_EIO;
    *out = file;
    return 0;
}

// ---- The broker role (core/instance/broker_role.h) ----------------------------------------------

// The role, whichever transport runs it: the broker process's, or the in-process thread's.
static KernelBroker role;

static void close_socket(uintptr_t socket) { close((int)socket); }

// ---- The broker process -------------------------------------------------------------------------

// ---- Zero-trust Brokered I/O (refactor/45-sandbox.md, Phase 2) ----------------------------------

enum {
    LINUX_BROKER_IO = 100,
    LINUX_BROKER_IO_DIRECT_ATTACH = 101,
    BIO_DIRECT_SHARDS = 4,
    BIO_OPENAT = 1,
    BIO_FSTATAT = 2,
    BIO_READLINKAT = 3,
    BIO_MKDIRAT = 4,
    BIO_MKNODAT = 5,
    BIO_UNLINKAT = 6,
    BIO_FCHMODAT = 7,
    BIO_UTIMENSAT = 8,
    BIO_SYMLINKAT = 9,
    BIO_RENAMEAT2 = 10,
    BIO_LINKAT = 11,
    BIO_SOCKET = 12,
    BIO_FDPATH = 13,
    BIO_REGDIR = 14,
    BIO_FCHMOD = 15,
    BIO_OWNER = 16,
    BIO_FDLOCKS = 17,
    BIO_PAGEMAP = 18,
    BIO_LINKFILE = 19,
    BIO_SERIAL = 20,
    BIO_CACHE = 21,
    BIO_XATTR = 22,
    BIO_REOPEN = 23,
    BIO_HELD = 24,
    BIO_OPEN_WHOLE = 25,
    BIO_STAT_WHOLE = 26,
    BIO_INTERNAL_XATTR = 27,
    BIO_MAX_PAYLOAD = 4352,
    BIO_SHM_SHARDS = 4,
    BIO_SHM_SLOTS_PER_SHARD = 4,
    BIO_SLOT_FREE = 0,
    BIO_SLOT_CLAIMED = 1,
    BIO_SLOT_READY = 2,
    BIO_SLOT_DONE = 3,
    BIO_DIR_TABLE_CAP = 4096,
};

typedef struct {
    uint32_t subop;
    int32_t arg1;
    uint32_t arg2;
    int32_t arg3;
    int32_t dir1;
    int32_t dir2;
    uint16_t len1;
    uint16_t len2;
    unsigned char data[4096];
} BioShmReq;

typedef struct {
    int32_t error;
    uint32_t data_len;
    unsigned char data[4096];
} BioShmRep;

typedef struct {
    _Atomic uint32_t state;
    _Atomic uint32_t worker_sleeping;
    BioShmReq req;
    BioShmRep rep;
} BioShmSlot;

typedef struct {
    _Atomic uint32_t doorbell;
    _Atomic uint32_t broker_sleeping;
    BioShmSlot slots[BIO_SHM_SLOTS_PER_SHARD];
} BioShmShard;

typedef struct {
    _Atomic uint32_t shutdown;
    BioShmShard shards[BIO_SHM_SHARDS];
} BioShm;

static struct {
    KernelLocalInstance instance; // the shared memory, which the broker reports deaths into
    pid_t first;                  // guest pid 1's host process
    int first_pidfd;
    LinuxInstanceControl *control; // the instance's name, which the broker answers at; NULL: the broker is in-process
    int caged;                    // worker-side flag: seccomp cage active
    int deny_net;                 // broker-side flag: --egress deny active
    BioShm *shm;                  // MAP_SHARED metadata channel between broker and all workers
    // Broker-side dir_handle table (1..BIO_DIR_TABLE_CAP-1), deduplicated by (dev, ino).
    _Atomic int dir_fds[BIO_DIR_TABLE_CAP];
    _Atomic uint8_t dir_ro[BIO_DIR_TABLE_CAP];
    dev_t dir_dev[BIO_DIR_TABLE_CAP];
    ino_t dir_ino[BIO_DIR_TABLE_CAP];
    _Atomic uint32_t dir_count;
    PosixDirectShard direct_shards[BIO_DIRECT_SHARDS];
    unsigned direct_next;
    // Broker-side canonical mount policy (populated before fork; immutable to workers).
    struct {
        char path[4096];
        size_t len;
        int read_only;
    } mounts[64];
    size_t mount_count;
    // Worker-side direct-mapped dir_fd -> dir_handle cache (handle == 0 means empty).
    struct {
        int fd;
        int32_t handle;
    } wdirs[256];
} broker;

void linux_broker_set_caged(int caged) { broker.caged = caged; }

// The instance's serial ports, as the process that forks the broker authorized them.
static const HostSerialConfig *serials;
void linux_broker_set_serials(const HostSerialConfig *config) { serials = config; }
int linux_broker_is_caged(void) { return broker.caged; }

void linux_broker_forget_dir(int dir_fd) {
    if (dir_fd < 0) return;
    unsigned idx = (unsigned)dir_fd & 255u;
    if (broker.wdirs[idx].handle && broker.wdirs[idx].fd == dir_fd) broker.wdirs[idx].handle = 0;
}

void linux_broker_add_mount(const char *host_path, int read_only) {
    if (!host_path || !*host_path || broker.mount_count >= 64) return;
    char resolved[4096];
    if (!realpath(host_path, resolved)) return;
    size_t len = strlen(resolved);
    while (len > 1 && resolved[len - 1] == '/') resolved[--len] = '\0';
    memcpy(broker.mounts[broker.mount_count].path, resolved, len + 1);
    broker.mounts[broker.mount_count].len = len;
    broker.mounts[broker.mount_count].read_only = read_only ? 1 : 0;
    broker.mount_count++;
}

static int bio_path_is_readonly(const char *path) {
    if (!broker.mount_count) return 0;
    size_t best_len = 0;
    int best_ro = 1; // fail-closed if path matches no configured mount
    for (size_t i = 0; i < broker.mount_count; ++i) {
        size_t mlen = broker.mounts[i].len;
        const char *mpath = broker.mounts[i].path;
        int match = (mlen == 1 && mpath[0] == '/') ||
                    (strncmp(path, mpath, mlen) == 0 && (path[mlen] == '\0' || path[mlen] == '/'));
        if (match && mlen >= best_len) {
            best_len = mlen;
            best_ro = broker.mounts[i].read_only;
        }
    }
    return best_ro;
}

static int bio_fd_is_readonly(int fd) {
    if (!broker.mount_count) return 0;
    char link[32], path[4096];
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    ssize_t n = readlink(link, path, sizeof(path) - 1);
    if (n <= 0) return 1; // fail-closed
    path[n] = '\0';
    return bio_path_is_readonly(path);
}

static int bio_dir_handle_is_readonly(int32_t handle) {
    if (handle <= 0 || handle >= BIO_DIR_TABLE_CAP) return 1;
    return atomic_load_explicit(&broker.dir_ro[handle], memory_order_acquire) != 0;
}

static inline void bio_cpu_pause(void) {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    __asm__ volatile("yield" ::: "memory");
#endif
}

// Single-read copy from shared memory into broker private stack memory to prevent Double-Fetch
// (TOCTOU): even if a malicious worker mutates shared memory concurrently during copy, all
// subsequent validation and syscalls read exclusively from the frozen private stack snapshot.
static void bio_shm_snapshot(void *dst, const volatile void *src, size_t n) {
    unsigned char *d = dst;
    const volatile unsigned char *s = src;
    for (size_t i = 0; i < n; ++i) d[i] = s[i];
    atomic_signal_fence(memory_order_acquire);
}

typedef struct {
    KernelBrokerRequest base;
    uint32_t subop;
    int32_t arg1;
    uint32_t arg2;
    int32_t arg3;
    uint16_t len1;
    uint16_t len2;
} BrokerIoRequest;

typedef struct {
    KernelBrokerReply base;
    uint32_t data_len;
    unsigned char data[4096];
} BrokerIoReply;

// Validates a single path component (no '/', no NUL, never "..") so a compromised worker
// cannot escape its pre-opened mount directory fds via the broker.
static int valid_component(const char *s, size_t len) {
    if (!len || len >= 256) return 0;
    if (len == 2 && s[0] == '.' && s[1] == '.') return 0;
    for (size_t i = 0; i < len; ++i)
        if (s[i] == '/' || s[i] == '\0') return 0;
    return 1;
}

static int valid_whole_path(const char *s, size_t len) {
    if (!len || len >= 4096 || s[0] == '/' || s[len - 1] == '/') return 0;
    size_t start = 0;
    for (size_t i = 0; i <= len; ++i) {
        if (i < len && s[i] == '\0') return 0;
        if (i == len || s[i] == '/') {
            size_t clen = i - start;
            if (!clen || clen >= 256) return 0;
            if (clen == 1 && s[start] == '.') return 0;
            if (clen == 2 && s[start] == '.' && s[start + 1] == '.') return 0;
            start = i + 1;
        }
    }
    return 1;
}

// The first answer to an open that waits for a peer (open_fifo_later): the open's own answer follows
// on the same reply socket, and only that wait may a signal for the guest end, as it ends the
// host's own wait in such an open. Every other answer is final, and its wait is never ended.
#define BIO_WAITING 1
#define BIO_FALLBACK 2

static _Thread_local PosixDirectClient bio_direct = {.fd = -1};

typedef struct {
    uint32_t pad;
    uint32_t size;
    BrokerIoRequest req;
    char name[256];
} BioDirectOpenFrame;

_Static_assert(offsetof(BioDirectOpenFrame, req) == offsetof(BioDirectOpenFrame, size) + sizeof(uint32_t),
               "direct open frame size must immediately precede req");

static int bio_direct_openat(int32_t dir_handle, const char *name, size_t len, int flags, unsigned mode, int *out_fd) {
    if (channel < 0 || len == 0 || len >= 256) return -2;
    KernelBrokerRequest attach = kernel_broker_request(LINUX_BROKER_IO_DIRECT_ATTACH, getpid(), 0);
    int fd = posix_direct_ensure(&bio_direct, channel, &attach, sizeof(attach));
    if (fd < 0) return -2;
    BioDirectOpenFrame frame = {
        .size = (uint32_t)(sizeof(BrokerIoRequest) + len),
        .req = {
            .base = kernel_broker_request(LINUX_BROKER_IO, getpid(), 0),
            .subop = BIO_OPENAT,
            .arg1 = flags,
            .arg2 = mode,
            .arg3 = dir_handle,
            .len1 = (uint16_t)len,
            .len2 = 0,
        },
    };
    memcpy(frame.name, name, len);
    if (posix_direct_write_all(fd, &frame.size, sizeof(frame.size) + frame.size, NULL, 0)) {
        posix_direct_reset(&bio_direct);
        return -2;
    }
    BrokerIoReply rep;
    size_t want = offsetof(BrokerIoReply, data);
    int got_fd = -1;
    size_t got_fds = 0;
    if (posix_direct_read_all(fd, &rep, want, &got_fd, 1, &got_fds)) {
        if (got_fd >= 0) close(got_fd);
        posix_direct_reset(&bio_direct);
        return -2;
    }
    if (rep.base.error == BIO_FALLBACK) {
        if (got_fd >= 0) close(got_fd);
        return -2; // blocking FIFO: let one-shot bio_call handle open_fifo_later
    }
    if (rep.base.error < 0) {
        if (got_fd >= 0) close(got_fd);
        errno = -rep.base.error;
        return -1;
    }
    *out_fd = got_fd;
    return 0;
}

typedef struct {
    uint32_t pad;
    uint32_t size;
    BrokerIoRequest req;
    char path[4096];
} BioDirectWholeFrame;

_Static_assert(offsetof(BioDirectWholeFrame, req) == offsetof(BioDirectWholeFrame, size) + sizeof(uint32_t),
               "direct whole frame size must immediately precede req");

static int bio_direct_open_whole(int32_t dir_handle, const char *path, size_t len, int flags, int *out_fd) {
    if (channel < 0 || !len || len >= 4096) {
        errno = ENOSYS;
        return -1;
    }
    KernelBrokerRequest attach = kernel_broker_request(LINUX_BROKER_IO_DIRECT_ATTACH, getpid(), 0);
    int fd = posix_direct_ensure(&bio_direct, channel, &attach, sizeof(attach));
    if (fd < 0) {
        errno = ENOSYS;
        return -1;
    }
    BioDirectWholeFrame frame;
    frame.pad = 0;
    frame.size = (uint32_t)(sizeof(BrokerIoRequest) + len);
    frame.req = (BrokerIoRequest){
        .base = kernel_broker_request(LINUX_BROKER_IO, getpid(), 0),
        .subop = BIO_OPEN_WHOLE,
        .arg1 = flags,
        .arg2 = 0,
        .arg3 = dir_handle,
        .len1 = (uint16_t)len,
        .len2 = 0,
    };
    memcpy(frame.path, path, len);
    if (posix_direct_write_all(fd, &frame.size, sizeof(frame.size) + frame.size, NULL, 0)) {
        posix_direct_reset(&bio_direct);
        errno = ENOSYS;
        return -1;
    }
    BrokerIoReply rep;
    size_t want = offsetof(BrokerIoReply, data);
    int got_fd = -1;
    size_t got_fds = 0;
    if (posix_direct_read_all(fd, &rep, want, &got_fd, 1, &got_fds)) {
        if (got_fd >= 0) close(got_fd);
        posix_direct_reset(&bio_direct);
        errno = ENOSYS;
        return -1;
    }
    if (rep.base.error < 0) {
        if (got_fd >= 0) close(got_fd);
        errno = -rep.base.error;
        return -1;
    }
    *out_fd = got_fd;
    return 0;
}

// One request on the channel and its answer, with a waiting open's second answer after its first.
// Returns 0, or -1 with errno: EINTR when a signal ended a waiting open (the broker then ends it
// too, as the reply socket closes), EIO for the channel's failures.
static int bio_exchange(const void *request, size_t size, const int *send_fds, size_t n_fds, BrokerIoReply *rep,
                        size_t want, int *file) {
    *file = -1;
    int reply[2];
    asking();
    if (n_fds >= IPC_FD_LIMIT || socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, reply)) {
        errno = EIO;
        return -1;
    }
    int fds[IPC_FD_LIMIT] = {reply[1]};
    if (n_fds) memcpy(fds + 1, send_fds, n_fds * sizeof(*send_fds));
    int error = ipc_send(channel, request, size, fds, n_fds + 1, 0) ? EIO : 0;
    close(reply[1]);
    for (int waiting = 0; !error;) {
        struct pollfd ready = {.fd = reply[0], .events = POLLIN};
        if (waiting && poll(&ready, 1, -1) < 0) {
            error = errno == EINTR ? EINTR : EIO;
            break;
        }
        size_t count;
        ssize_t bytes = ipc_receive(reply[0], rep, want, file, 1, &count, 0);
        while (bytes >= 0 && (size_t)bytes < want) {
            ssize_t more = read(reply[0], (char *)rep + bytes, want - (size_t)bytes);
            if (more < 0 && errno == EINTR) continue;
            if (more <= 0) bytes = -1;
            else bytes += more;
        }
        if (bytes < 0) error = EIO;
        else if (rep->base.error == BIO_WAITING && !waiting) waiting = 1;
        else break;
    }
    close(reply[0]);
    if (!error) return 0;
    if (*file >= 0) close(*file);
    *file = -1;
    errno = error;
    return -1;
}

static int bio_call(uint32_t subop, int32_t arg1, uint32_t arg2, int32_t arg3, const void *d1, size_t l1,
                    const void *d2, size_t l2, const int *send_fds, size_t n_fds, BrokerIoReply *reply,
                    size_t reply_size, int *out_fd) {
    if (channel < 0 || l1 > 4096 || l2 > 4096 || sizeof(BrokerIoRequest) + l1 + l2 > BIO_MAX_PAYLOAD) {
        errno = EIO;
        return -1;
    }
    unsigned char buf[BIO_MAX_PAYLOAD];
    BrokerIoRequest hdr = {
        .base = kernel_broker_request(LINUX_BROKER_IO, getpid(), 0),
        .subop = subop,
        .arg1 = arg1,
        .arg2 = arg2,
        .arg3 = arg3,
        .len1 = (uint16_t)l1,
        .len2 = (uint16_t)l2,
    };
    memcpy(buf, &hdr, sizeof(hdr));
    if (l1) memcpy(buf + sizeof(hdr), d1, l1);
    if (l2) memcpy(buf + sizeof(hdr) + l1, d2, l2);
    int fd = -1;
    BrokerIoReply local_reply;
    BrokerIoReply *rep = reply ? reply : &local_reply;
    size_t want = reply ? reply_size : offsetof(BrokerIoReply, data);
    memset(rep, 0, want);
    if (bio_exchange(buf, sizeof(hdr) + l1 + l2, send_fds, n_fds, rep, want, &fd)) return -1;
    if (out_fd) *out_fd = fd;
    else if (fd >= 0) close(fd);
    if (rep->base.error < 0) {
        if (out_fd && *out_fd >= 0) {
            close(*out_fd);
            *out_fd = -1;
        }
        errno = -rep->base.error;
        return -1;
    }
    return 0;
}

static int32_t bio_resolve_dir(int dir_fd) {
    if (!broker.shm || dir_fd < 0) return 0;
    unsigned idx = (unsigned)dir_fd & 255u;
    if (broker.wdirs[idx].handle && broker.wdirs[idx].fd == dir_fd) return broker.wdirs[idx].handle;
    BrokerIoReply rep;
    if (bio_call(BIO_REGDIR, 0, 0, 0, NULL, 0, NULL, 0, &dir_fd, 1, &rep, offsetof(BrokerIoReply, data), NULL))
        return 0;
    int32_t h = (int32_t)rep.base.handle;
    if (h > 0) {
        broker.wdirs[idx].fd = dir_fd;
        broker.wdirs[idx].handle = h;
    }
    return h;
}

// Fast shared-memory RPC for non-fd metadata operations (0 socketpair, 0 SCM_RIGHTS, 0 futex in bursts).
// Returns 0 on success, -1 with errno set on error, or -2 if SHM is unavailable (caller falls back to AF_UNIX).
static int bio_shm_call(uint32_t subop, int32_t arg1, uint32_t arg2, int32_t arg3, int dir1_fd, int dir2_fd,
                        const void *d1, size_t l1, const void *d2, size_t l2, void *out_buf, size_t out_cap,
                        uint32_t *out_len) {
    BioShm *shm = broker.shm;
    if (!shm || l1 + l2 > 4096) return -2;
    int32_t h1 = bio_resolve_dir(dir1_fd);
    if (h1 <= 0) return -2;
    int32_t h2 = dir2_fd >= 0 ? bio_resolve_dir(dir2_fd) : 0;
    if (dir2_fd >= 0 && h2 <= 0) return -2;

    static _Thread_local unsigned shm_shard_hint = 0;
    if (!shm_shard_hint) shm_shard_hint = ((unsigned)syscall(SYS_gettid) % BIO_SHM_SHARDS) + 1u;
    unsigned base_shard = shm_shard_hint - 1u;

    BioShmShard *shard = NULL;
    BioShmSlot *slot = NULL;
    for (unsigned tries = 0; tries < 64 && !slot; ++tries) {
        for (unsigned s = 0; s < BIO_SHM_SHARDS && !slot; ++s) {
            BioShmShard *cand = &shm->shards[(base_shard + s) % BIO_SHM_SHARDS];
            for (unsigned i = 0; i < BIO_SHM_SLOTS_PER_SHARD; ++i) {
                uint32_t expected = BIO_SLOT_FREE;
                if (atomic_compare_exchange_strong_explicit(&cand->slots[i].state, &expected, BIO_SLOT_CLAIMED,
                                                            memory_order_acquire, memory_order_relaxed)) {
                    shard = cand;
                    slot = &cand->slots[i];
                    break;
                }
            }
        }
        if (!slot) bio_cpu_pause();
    }
    if (!slot) return -2;

    slot->req.subop = subop;
    slot->req.arg1 = arg1;
    slot->req.arg2 = arg2;
    slot->req.arg3 = arg3;
    slot->req.dir1 = h1;
    slot->req.dir2 = h2;
    slot->req.len1 = (uint16_t)l1;
    slot->req.len2 = (uint16_t)l2;
    if (l1) memcpy(slot->req.data, d1, l1);
    if (l2) memcpy(slot->req.data + l1, d2, l2);
    atomic_store_explicit(&slot->worker_sleeping, 0, memory_order_relaxed);
    atomic_store_explicit(&slot->state, BIO_SLOT_READY, memory_order_release);

    atomic_fetch_add_explicit(&shard->doorbell, 1, memory_order_seq_cst);
    if (atomic_load_explicit(&shard->broker_sleeping, memory_order_seq_cst))
        syscall(SYS_futex, &shard->doorbell, FUTEX_WAKE, 1, NULL, NULL, 0);

    for (unsigned spin = 0; spin < 200; ++spin) {
        if (atomic_load_explicit(&slot->state, memory_order_acquire) == BIO_SLOT_DONE) goto done;
        bio_cpu_pause();
    }
    // The answer's wake-up (serve_shm_slot): each side stores its word, then loads the other's, all
    // four sequentially consistent, so that the broker sees this thread asleep or this thread sees
    // the answer, never neither.
    while (atomic_load_explicit(&slot->state, memory_order_acquire) != BIO_SLOT_DONE) {
        atomic_store_explicit(&slot->worker_sleeping, 1, memory_order_seq_cst);
        if (atomic_load_explicit(&slot->state, memory_order_seq_cst) == BIO_SLOT_DONE) break;
        syscall(SYS_futex, &slot->state, FUTEX_WAIT, BIO_SLOT_READY, NULL, NULL, 0);
    }
done:
    atomic_store_explicit(&slot->worker_sleeping, 0, memory_order_relaxed);
    int32_t err = slot->rep.error;
    uint32_t dlen = slot->rep.data_len;
    if (err >= 0 && out_buf && dlen) {
        size_t n = dlen < out_cap ? dlen : out_cap;
        memcpy(out_buf, slot->rep.data, n);
    }
    if (out_len) *out_len = dlen;
    atomic_store_explicit(&slot->state, BIO_SLOT_FREE, memory_order_release);
    if (err < 0) {
        errno = -err;
        return -1;
    }
    return err;
}

int linux_broker_openat(int dir_fd, const char *name, int flags, unsigned mode) {
    int out = -1;
    size_t len = strlen(name);
    int32_t h = bio_resolve_dir(dir_fd);
    if (h > 0) {
        int rc = bio_direct_openat(h, name, len, flags, mode, &out);
        if (rc != -2) {
            if (rc < 0) return -1;
            linux_broker_forget_dir(out);
            return out;
        }
        if (bio_call(BIO_OPENAT, flags, mode, h, name, len, NULL, 0, NULL, 0, NULL, 0, &out)) return -1;
    } else {
        if (bio_call(BIO_OPENAT, flags, mode, 0, name, len, NULL, 0, &dir_fd, 1, NULL, 0, &out)) return -1;
    }
    linux_broker_forget_dir(out);
    return out;
}

int linux_broker_open_no_links(int dir_fd, const char *path, int flags) {
    size_t len = strlen(path);
    int32_t h = bio_resolve_dir(dir_fd);
    if (h <= 0) {
        errno = ENOSYS;
        return -1;
    }
    int out = -1;
    if (bio_direct_open_whole(h, path, len, flags, &out)) return -1;
    linux_broker_forget_dir(out);
    return out;
}

int linux_broker_stat_whole(int dir_fd, const char *path, int nofollow, void *stat_buf, size_t stat_size,
                            unsigned char *owner_buf, size_t owner_cap, size_t *owner_len,
                            char *link_buf, size_t link_cap, size_t *link_len) {
    size_t len = strlen(path);
    if (!len || len >= 4096) {
        errno = ENOSYS;
        return -1;
    }
    unsigned char reply[4096];
    uint32_t dlen = 0;
    int rc = bio_shm_call(BIO_STAT_WHOLE, nofollow ? 1 : 0, 0, 0, dir_fd, -1, path, len, NULL, 0,
                          reply, sizeof(reply), &dlen);
    if (rc == -2) {
        errno = ENOSYS;
        return -1;
    }
    if (rc < 0) return -1;
    if (rc == 1) {
        if (!link_buf || dlen >= link_cap) {
            errno = ENOSYS;
            return -1;
        }
        if (dlen) memcpy(link_buf, reply, dlen);
        if (link_len) *link_len = dlen;
        return 1;
    }
    if (dlen < stat_size) {
        errno = EIO;
        return -1;
    }
    memcpy(stat_buf, reply, stat_size);
    size_t olen = dlen - stat_size;
    if (owner_len) *owner_len = 0;
    if (olen > 0 && owner_buf && olen <= owner_cap) {
        memcpy(owner_buf, reply + stat_size, olen);
        if (owner_len) *owner_len = olen;
    }
    return 0;
}

int linux_broker_fstatat(int dir_fd, const char *name, void *stat_buf, size_t stat_size, int flags) {
    uint32_t dlen = 0;
    int rc = bio_shm_call(BIO_FSTATAT, flags, 0, 0, dir_fd, -1, name, strlen(name), NULL, 0, stat_buf, stat_size,
                          &dlen);
    if (rc != -2) {
        if (rc < 0) return -1;
        if (dlen != stat_size) {
            errno = EIO;
            return -1;
        }
        return 0;
    }
    BrokerIoReply rep;
    if (bio_call(BIO_FSTATAT, flags, 0, 0, name, strlen(name), NULL, 0, &dir_fd, 1, &rep,
                 offsetof(BrokerIoReply, data) + sizeof(struct stat), NULL))
        return -1;
    if (rep.data_len != stat_size) {
        errno = EIO;
        return -1;
    }
    memcpy(stat_buf, rep.data, stat_size);
    return 0;
}

ssize_t linux_broker_readlinkat(int dir_fd, const char *name, char *out, size_t cap) {
    uint32_t dlen = 0;
    int rc = bio_shm_call(BIO_READLINKAT, 0, 0, 0, dir_fd, -1, name, strlen(name), NULL, 0, out, cap, &dlen);
    if (rc != -2) return rc < 0 ? -1 : (ssize_t)(dlen < cap ? dlen : cap);
    BrokerIoReply rep;
    if (bio_call(BIO_READLINKAT, 0, 0, 0, name, strlen(name), NULL, 0, &dir_fd, 1, &rep, sizeof(rep), NULL)) return -1;
    size_t n = rep.data_len < cap ? rep.data_len : cap;
    if (n) memcpy(out, rep.data, n);
    return (ssize_t)n;
}

int linux_broker_mkdirat(int dir_fd, const char *name, unsigned mode) {
    int rc = bio_shm_call(BIO_MKDIRAT, 0, mode, 0, dir_fd, -1, name, strlen(name), NULL, 0, NULL, 0, NULL);
    if (rc != -2) return rc;
    return bio_call(BIO_MKDIRAT, 0, mode, 0, name, strlen(name), NULL, 0, &dir_fd, 1, NULL, 0, NULL);
}

int linux_broker_mknodat(int dir_fd, const char *name, unsigned mode) {
    int rc = bio_shm_call(BIO_MKNODAT, 0, mode, 0, dir_fd, -1, name, strlen(name), NULL, 0, NULL, 0, NULL);
    if (rc != -2) return rc;
    return bio_call(BIO_MKNODAT, 0, mode, 0, name, strlen(name), NULL, 0, &dir_fd, 1, NULL, 0, NULL);
}

int linux_broker_unlinkat(int dir_fd, const char *name, int flags) {
    int rc = bio_shm_call(BIO_UNLINKAT, flags, 0, 0, dir_fd, -1, name, strlen(name), NULL, 0, NULL, 0, NULL);
    if (rc != -2) return rc;
    return bio_call(BIO_UNLINKAT, flags, 0, 0, name, strlen(name), NULL, 0, &dir_fd, 1, NULL, 0, NULL);
}

int linux_broker_fchmodat(int dir_fd, const char *name, unsigned mode) {
    // Only brokered opens invalidate the shared directory handle cache. With Landlock
    // the worker opens directories directly, so pass the current descriptor each time.
    if (linux_broker_is_caged()) {
        int rc = bio_shm_call(BIO_FCHMODAT, 0, mode, 0, dir_fd, -1, name, strlen(name), NULL, 0, NULL, 0, NULL);
        if (rc != -2) return rc;
    }
    return bio_call(BIO_FCHMODAT, 0, mode, 0, name, strlen(name), NULL, 0, &dir_fd, 1, NULL, 0, NULL);
}

int linux_broker_utimensat(int dir_fd, const char *name, const void *times_buf, size_t times_size, int flags) {
    int rc = bio_shm_call(BIO_UTIMENSAT, flags, 0, 0, dir_fd, -1, name, strlen(name), times_buf, times_size, NULL, 0,
                          NULL);
    if (rc != -2) return rc;
    return bio_call(BIO_UTIMENSAT, flags, 0, 0, name, strlen(name), times_buf, times_size, &dir_fd, 1, NULL, 0, NULL);
}

int linux_broker_symlinkat(const char *target, int dir_fd, const char *name) {
    int rc = bio_shm_call(BIO_SYMLINKAT, 0, 0, 0, dir_fd, -1, name, strlen(name), target, strlen(target), NULL, 0,
                          NULL);
    if (rc != -2) return rc;
    return bio_call(BIO_SYMLINKAT, 0, 0, 0, name, strlen(name), target, strlen(target), &dir_fd, 1, NULL, 0, NULL);
}

int linux_broker_renameat2(int from_dir, const char *from_name, int to_dir, const char *to_name, unsigned flags) {
    int rc = bio_shm_call(BIO_RENAMEAT2, 0, flags, 0, from_dir, to_dir, from_name, strlen(from_name), to_name,
                          strlen(to_name), NULL, 0, NULL);
    if (rc != -2) return rc;
    int fds[2] = {from_dir, to_dir};
    return bio_call(BIO_RENAMEAT2, 0, flags, 0, from_name, strlen(from_name), to_name, strlen(to_name), fds, 2, NULL, 0,
                    NULL);
}

int linux_broker_linkat(int from_dir, const char *from_name, int to_dir, const char *to_name, int flags) {
    int rc = bio_shm_call(BIO_LINKAT, flags, 0, 0, from_dir, to_dir, from_name, strlen(from_name), to_name,
                          strlen(to_name), NULL, 0, NULL);
    if (rc != -2) return rc;
    int fds[2] = {from_dir, to_dir};
    return bio_call(BIO_LINKAT, flags, 0, 0, from_name, strlen(from_name), to_name, strlen(to_name), fds, 2, NULL, 0,
                    NULL);
}

int linux_broker_reopen(int fd, int flags) {
    int out = -1;
    if (bio_call(BIO_REOPEN, flags, 0, 0, NULL, 0, NULL, 0, &fd, 1, NULL, 0, &out)) return -1;
    return out;
}

ssize_t linux_broker_fdpath(int fd, char *out, size_t cap) {
    BrokerIoReply rep;
    if (bio_call(BIO_FDPATH, 0, 0, 0, NULL, 0, NULL, 0, &fd, 1, &rep, sizeof(rep), NULL)) return -1;
    size_t n = rep.data_len < cap ? rep.data_len : cap;
    if (n) memcpy(out, rep.data, n);
    return (ssize_t)n;
}

int linux_broker_socket(int domain, int type, int protocol) {
    int out = -1;
    if (bio_call(BIO_SOCKET, domain, (uint32_t)type, protocol, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &out)) return -1;
    return out;
}

int linux_broker_serial_open(unsigned port, unsigned flags, int *out) {
    *out = -1;
    if (!bio_call(BIO_SERIAL, (int32_t)port, flags, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, out)) return 0;
    return errno ? errno : EIO;
}

int linux_broker_link_file(int file, int dir_fd, const char *name) {
    int fds[2] = {dir_fd, file};
    return bio_call(BIO_LINKFILE, 0, 0, 0, name, strlen(name), NULL, 0, fds, 2, NULL, 0, NULL);
}

int linux_broker_fchmod(int fd, unsigned mode) {
    return bio_call(BIO_FCHMOD, 0, mode & HOST_FILE_PERMISSIONS, 0, NULL, 0, NULL, 0, &fd, 1, NULL, 0, NULL);
}

int linux_broker_pagemap(uint64_t first_page, size_t count, uint64_t *entries) {
    BrokerIoReply rep;
    if (count > sizeof(rep.data) / sizeof(uint64_t)) {
        errno = EINVAL;
        return -1;
    }
    if (bio_call(BIO_PAGEMAP, (int32_t)count, 0, 0, &first_page, sizeof(first_page), NULL, 0, NULL, 0, &rep,
                 sizeof(rep), NULL))
        return -1;
    if (rep.data_len != count * sizeof(uint64_t)) {
        errno = EIO;
        return -1;
    }
    memcpy(entries, rep.data, rep.data_len);
    return 0;
}

int linux_broker_held(uint64_t first_page, uint64_t pages, uint64_t *run_first, uint64_t *run_pages, uint64_t *looked) {
    BrokerIoReply rep;
    uint64_t range[2] = {first_page, pages}, run[3];
    if (bio_call(BIO_HELD, 0, 0, 0, range, sizeof(range), NULL, 0, NULL, 0, &rep, sizeof(rep), NULL)) return -1;
    if (rep.data_len != sizeof(run)) {
        errno = EIO;
        return -1;
    }
    memcpy(run, rep.data, sizeof(run));
    *run_first = run[0];
    *run_pages = run[1];
    *looked = run[2];
    return 0;
}

// PAGEMAP_SCAN's argument and what it fills (linux/fs.h, Linux 6.7), which the C libraries' headers
// may not have yet.
typedef struct {
    uint64_t start, end, categories;
} PagemapRegion;
typedef struct {
    uint64_t size, flags, start, end, walk_end, vec, vec_len, max_pages, category_inverted, category_mask,
        category_anyof_mask, return_mask;
} PagemapScan;
enum { PAGEMAP_PAGE = 4096, PAGE_IS_PRESENT = 1 << 3, PAGE_IS_SWAPPED = 1 << 4 };

// What the entries read a batch at a time look at, at most, in one call: 1 GiB of address space, about
// 0.7 ms (linux_pagemap_held).
enum { PAGEMAP_HELD_LOOK = 1 << 18 };

int linux_pagemap_held(int map, uint64_t first_page, uint64_t pages, uint64_t *run_first, uint64_t *run_pages,
                       uint64_t *looked) {
    *run_first = first_page;
    *run_pages = 0;
    *looked = pages;
    if (!pages || first_page > UINT64_MAX / PAGEMAP_PAGE - pages) return pages ? -LINUX_EINVAL : 0;
    // One region, of pages that are either (any of the mask), which ends where one is neither: the
    // first run. No category is returned, so that present and swapped pages make one run.
    PagemapRegion region = {0};
    PagemapScan scan = {.size = sizeof(scan), .start = first_page * PAGEMAP_PAGE,
                        .end = (first_page + pages) * PAGEMAP_PAGE, .vec = (uintptr_t)&region, .vec_len = 1,
                        .category_anyof_mask = PAGE_IS_PRESENT | PAGE_IS_SWAPPED};
    long found = ioctl(map, _IOWR('f', 16, PagemapScan), &scan); // PAGEMAP_SCAN
    if (found >= 0) {
        if (found) *run_first = region.start / PAGEMAP_PAGE, *run_pages = (region.end - region.start) / PAGEMAP_PAGE;
        return 0;
    }
    // Before Linux 6.7 (ENOTTY), or refused: the entries, of PAGEMAP_HELD_LOOK pages at most; the
    // caller asks again from where this stopped.
    uint64_t entries[512];
    if (pages > PAGEMAP_HELD_LOOK) *looked = pages = PAGEMAP_HELD_LOOK;
    for (uint64_t done = 0; done < pages;) {
        size_t count = pages - done < 512 ? (size_t)(pages - done) : 512;
        ssize_t got;
        do got = pread(map, entries, count * sizeof(uint64_t), (off_t)((first_page + done) * sizeof(uint64_t)));
        while (got < 0 && errno == EINTR);
        if (got < 0) return linux_error(errno);
        if ((size_t)got != count * sizeof(uint64_t)) return -LINUX_EIO;
        for (size_t i = 0; i < count; ++i) {
            if (entries[i] >> 62) { // bit 62 swapped, 63 present
                if (!*run_pages) *run_first = first_page + done + i;
                ++*run_pages;
            } else if (*run_pages) {
                return 0;
            }
        }
        done += count;
    }
    return 0;
}

ssize_t linux_broker_fd_locks(int fd, char *out, size_t cap) {
    BrokerIoReply rep;
    if (bio_call(BIO_FDLOCKS, fd, 0, 0, NULL, 0, NULL, 0, NULL, 0, &rep, sizeof(rep), NULL)) return -1;
    if (rep.data_len >= cap) {
        errno = ENOSPC;
        return -1;
    }
    memcpy(out, rep.data, rep.data_len);
    out[rep.data_len] = 0;
    return (ssize_t)rep.data_len;
}

int linux_broker_futimens(int fd, const struct timespec times[2]) {
    return bio_call(BIO_UTIMENSAT, 0, 0, 0, ".", 1, times, sizeof(struct timespec) * 2, &fd, 1, NULL, 0, NULL);
}

ssize_t linux_broker_owner(int dir, const char *name, int nofollow, HostOwnerOp op, void *value, size_t size) {
    (void)nofollow; // the broker never follows a name's symbolic link
    BrokerIoReply rep;
    int writing = op == HOST_OWNER_SET;
    size_t room = size < sizeof(rep.data) ? size : sizeof(rep.data);
    if (bio_call(BIO_OWNER, (int32_t)op, 0, (int32_t)room, name, strlen(name), writing ? value : NULL,
                 writing ? size : 0, &dir, 1, &rep, sizeof(rep), NULL))
        return -1;
    if (op != HOST_OWNER_GET && op != HOST_OWNER_STAT) return 0;
    if (rep.data_len > room) {
        errno = EIO;
        return -1;
    }
    memcpy(value, rep.data, rep.data_len);
    return (ssize_t)rep.data_len;
}

// BIO_XATTR's arg2: the set's KXATTR_CREATE and KXATTR_REPLACE, and how the file and the value are given.
enum {
    BIO_XATTR_FLAGS = KXATTR_CREATE | KXATTR_REPLACE,
    BIO_XATTR_DESCRIPTOR = 0x100, // the open file itself, by its f* calls alone (host_xattr_at's NULL name)
    BIO_XATTR_IN_FILE = 0x200,    // the set's value is in the file sent after the directory, not in d2
    // A set's value up to this size travels in the request, after the attribute's name and its NUL; a
    // larger one (up to Linux's 64 KiB) in a memfd. A value or list read that is larger than a reply's
    // data comes back in a memfd the broker sends.
    BIO_XATTR_INLINE = 2048,
};

static int read_whole(int fd, void *out, size_t size) {
    for (size_t done = 0; done < size;) {
        ssize_t got = pread(fd, (char *)out + done, size - done, (off_t)done);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return -1;
        done += (size_t)got;
    }
    return 0;
}

static int write_whole(int fd, const void *data, size_t size) {
    for (size_t done = 0; done < size;) {
        ssize_t put = write(fd, (const char *)data + done, size - done);
        if (put < 0 && errno == EINTR) continue;
        if (put <= 0) return -1;
        done += (size_t)put;
    }
    return 0;
}

// The bytes in a new memfd: its descriptor, or -1 with errno.
static int bytes_in_memfd(const void *data, size_t size) {
    int fd = (int)syscall(SYS_memfd_create, "vmia-xattr", 1u /* MFD_CLOEXEC */);
    if (fd < 0) return -1;
    if (write_whole(fd, data, size)) {
        int saved = errno ? errno : EIO;
        close(fd);
        errno = saved;
        return -1;
    }
    return fd;
}

ssize_t linux_broker_xattr(int dir, const char *name, int nofollow, KernelXattrOperation op, const char *attribute,
                           void *value, size_t size, unsigned flags) {
    (void)nofollow; // the broker never follows a name: a caged worker's walk has resolved its links
    size_t attribute_length = op == KXATTR_LIST || !attribute ? 0 : strlen(attribute);
    if (op != KXATTR_LIST && (!attribute_length || attribute_length > KXATTR_NAME_MAX)) {
        errno = attribute_length ? ERANGE : EINVAL;
        return -1;
    }
    if (size > KXATTR_VALUE_MAX) {
        if (op == KXATTR_SET) {
            errno = E2BIG;
            return -1;
        }
        size = KXATTR_VALUE_MAX;
    }
    unsigned char key[KXATTR_NAME_MAX + 1 + BIO_XATTR_INLINE];
    size_t key_length = attribute_length;
    if (attribute_length) memcpy(key, attribute, attribute_length);
    int fds[2] = {dir, -1};
    uint32_t mode = (flags & BIO_XATTR_FLAGS) | (name ? 0 : BIO_XATTR_DESCRIPTOR);
    if (op == KXATTR_SET && size <= BIO_XATTR_INLINE) {
        key[key_length++] = 0;
        if (size) memcpy(key + key_length, value, size);
        key_length += size;
    } else if (op == KXATTR_SET) {
        if ((fds[1] = bytes_in_memfd(value, size)) < 0) return -1;
        mode |= BIO_XATTR_IN_FILE;
    }
    const char *file = name ? name : ".";
    BrokerIoReply rep;
    int out = -1;
    int failed = bio_call(BIO_XATTR, (int32_t)op, mode, (int32_t)size, file, strlen(file), key, key_length, fds,
                          fds[1] >= 0 ? 2 : 1, &rep, sizeof(rep), &out);
    if (fds[1] >= 0) close(fds[1]);
    if (failed) return -1;
    ssize_t result = 0;
    if (op == KXATTR_GET || op == KXATTR_LIST) {
        // What was read: none for a size query, else in the reply or, larger, in the memfd sent.
        result = (ssize_t)rep.data_len;
        int whole = 1;
        if (size && rep.data_len > size) whole = 0;
        else if (size && out >= 0) whole = !read_whole(out, value, rep.data_len);
        else if (size && rep.data_len > sizeof(rep.data)) whole = 0;
        else if (size) memcpy(value, rep.data, rep.data_len);
        if (!whole) {
            errno = EIO;
            result = -1;
        }
    }
    if (out >= 0) close(out);
    return result;
}

ssize_t linux_broker_internal_xattr(int fd, KernelXattrOperation op, const char *attribute, void *value, size_t size) {
    if (!attribute || !*attribute || (op != KXATTR_GET && op != KXATTR_SET && op != KXATTR_REMOVE)) {
        errno = EINVAL;
        return -1;
    }
    size_t attr_len = strlen(attribute);
    if (attr_len > KXATTR_NAME_MAX || size > 256) {
        errno = EINVAL;
        return -1;
    }
    unsigned char key[KXATTR_NAME_MAX + 1 + 256];
    memcpy(key, attribute, attr_len);
    size_t key_len = attr_len;
    if (op == KXATTR_SET) {
        key[key_len++] = 0;
        if (size) memcpy(key + key_len, value, size);
        key_len += size;
    }
    BrokerIoReply rep;
    int fds[1] = {fd};
    if (bio_call(BIO_INTERNAL_XATTR, (int32_t)op, 0, (int32_t)size, ".", 1, key, key_len, fds, 1, &rep, sizeof(rep),
                 NULL))
        return -1;
    if (op == KXATTR_GET && size && value && rep.data_len) {
        size_t copy = rep.data_len < size ? rep.data_len : size;
        memcpy(value, rep.data, copy);
    }
    return op == KXATTR_GET ? (ssize_t)rep.data_len : 0;
}

// A member is a descendant: the broker is every member's nearest subreaper, so a member's parent
// only ever moves closer to it, and nothing outside its tree enters it.
enum { MEMBER_CACHE_SIZE = 128 };
static struct {
    pid_t pid;
    int pidfd;
} member_cache[MEMBER_CACHE_SIZE];
static unsigned member_cache_next;

static int broker_pidfd_open(pid_t pid) {
#ifdef __ANDROID__
    // Android's untrusted_app seccomp filter kills processes with SIGSYS on SYS_pidfd_open (434).
    (void)pid;
    errno = ENOSYS;
    return -1;
#else
    return (int)syscall(SYS_pidfd_open, pid, 0);
#endif
}

static int alive(int pidfd) { return !syscall(SYS_pidfd_send_signal, pidfd, 0, NULL, 0); }

static int member_walk(pid_t pid) {
    pid_t self = getpid();
    if (pid <= 0 || pid == self) return -LINUX_ESRCH;
    for (unsigned depth = 0; depth < ANCESTRY_LIMIT; ++depth) {
        pid = linux_host_parent(pid);
        if (pid == self) return 0;
        if (pid <= 1) return -LINUX_ESRCH;
    }
    return -LINUX_ESRCH;
}

static int member(void *context, int64_t process) {
    (void)context;
    pid_t pid = (pid_t)process;
    if (process <= 0 || process != pid) return -LINUX_ESRCH;
    for (unsigned i = 0; i < MEMBER_CACHE_SIZE; ++i) {
        if (member_cache[i].pid == pid && member_cache[i].pidfd > 0) {
            if (alive(member_cache[i].pidfd)) return 0;
            close(member_cache[i].pidfd);
            member_cache[i].pid = 0;
            member_cache[i].pidfd = 0;
            break;
        }
    }
    if (member_walk(pid)) return -LINUX_ESRCH;
    int pidfd = broker_pidfd_open(pid);
    if (pidfd >= 0) {
        // Re-verify ancestry after pidfd_open to close any PID-reuse TOCTOU window.
        if (!member_walk(pid)) {
            unsigned slot = member_cache_next++ & (MEMBER_CACHE_SIZE - 1);
            if (member_cache[slot].pidfd > 0) close(member_cache[slot].pidfd);
            member_cache[slot].pid = pid;
            member_cache[slot].pidfd = pidfd;
        } else {
            close(pidfd);
            return -LINUX_ESRCH;
        }
    }
    return 0;
}

// The descriptor opened anew through /proc, where pidfd_getfd is refused (Yama's scope 2 or 3, or
// a kernel without it): following /proc/PID/fd/N needs only read access to the process.
static int reopen(pid_t source, int64_t handle) {
    char path[64], text[512];
    snprintf(path, sizeof(path), "/proc/%d/fdinfo/%lld", (int)source, (long long)handle);
    int info = open(path, O_RDONLY | O_CLOEXEC);
    if (info < 0) return errno == ENOENT ? -LINUX_EBADF : linux_error(errno);
    ssize_t size = read(info, text, sizeof(text) - 1);
    close(info);
    if (size <= 0) return -LINUX_EBADF;
    text[size] = 0;
    char *field = strstr(text, "flags:");
    unsigned long flags = field ? strtoul(field + 6, NULL, 8) : 0;
    snprintf(path, sizeof(path), "/proc/%d/fd/%lld", (int)source, (long long)handle);
    int fd = open(path, (int)(flags & (O_ACCMODE | O_APPEND | O_NONBLOCK)) | O_CLOEXEC | O_NOCTTY);
    // A socket or an anonymous inode cannot be opened by path.
    return fd >= 0 ? fd : errno == ENOENT ? -LINUX_EBADF : -LINUX_EPERM;
}

static int import(void *context, int64_t requester, int64_t source, int64_t handle, int64_t *out, uint32_t *flags) {
    (void)requester;
    if (handle > INT32_MAX) return -LINUX_EBADF;
    // The pidfd first, then the check: a pid is not reused while its process exists, so when the
    // pidfd's process still lives after the check, the check was about it.
    int pidfd = broker_pidfd_open((pid_t)source);
    if (pidfd < 0 && errno != ENOSYS) return errno == ESRCH ? -LINUX_ESRCH : linux_error(errno);
    int error = member(context, source);
    if (!error && pidfd >= 0 && !alive(pidfd)) error = -LINUX_ESRCH;
    int fd = -1;
    if (!error && pidfd >= 0) {
        fd = (int)syscall(SYS_pidfd_getfd, pidfd, (int)handle, 0);
        if (fd < 0 && errno == EBADF) error = -LINUX_EBADF;
        else if (fd < 0 && errno == ESRCH) error = -LINUX_ESRCH;
        else if (fd < 0 && errno != EPERM && errno != ENOSYS) error = linux_error(errno);
    }
    if (!error && fd < 0) {
        fd = reopen((pid_t)source, handle);
        if (fd < 0) error = fd;
        else if ((pidfd >= 0 && !alive(pidfd)) || member(context, source)) error = -LINUX_ESRCH; // the pid was another's
        else *flags |= KERNEL_BROKER_REOPENED;
        if (error && fd >= 0) close(fd);
    }
    if (pidfd >= 0) close(pidfd);
    if (error) return error;
    *out = fd;
    return 0;
}

// HOLD: the descriptor that came with the request, which is the requester's open file description.
static int take(void *context, int64_t requester, int64_t handle, int64_t received, int64_t *own) {
    (void)context, (void)requester, (void)handle;
    if (received < 0) return -LINUX_EBADF;
    int fd = fcntl((int)received, F_DUPFD_CLOEXEC, 0);
    if (fd < 0) return errno == EMFILE ? -LINUX_ENOBUFS : linux_error(errno);
    *own = fd;
    return 0;
}

// FETCH: a duplicate travels with the reply.
static int give(void *context, int64_t requester, int64_t own, int64_t *out) {
    (void)context, (void)requester;
    int fd = fcntl((int)own, F_DUPFD_CLOEXEC, 0);
    if (fd < 0) return linux_error(errno);
    *out = fd;
    return 0;
}

static void drop(void *context, int64_t own) {
    (void)context;
    close((int)own);
}

static const KernelBrokerHost broker_host = {
    .member = member, .import = import, .take = take, .give = give, .drop = drop};

// What the broker's own view of the instance lets go of (a dead member's queued messages).
static int release_own(Instance *instance, int64_t id) {
    (void)instance;
    return kernel_broker_release_own(&role, id);
}

static void reap_sockets(Instance *instance) {
    (void)instance;
    kernel_broker_reap(&role);
}

// A copy of an exported socket for the member that fetches it (kernel_broker_socket_copy).
static int copy_socket(uintptr_t socket, void *context) {
    int copy = fcntl((int)socket, F_DUPFD_CLOEXEC, 0);
    if (copy < 0) return -errno;
    *(int64_t *)context = copy;
    return 0;
}

// ---- Opens that wait for a peer -------------------------------------------------------------------
//
// Linux parks the open of a FIFO for reading alone or writing alone until the other end comes. The
// broker carries out every worker's open on one thread, so such an open is never made there: it
// would hold up every other request of the instance (and the broker's own signals) for as long as
// the guest's FIFO has no peer. It goes to a thread of its own, which answers on the request's
// reply socket. When the worker stops waiting (a guest signal ended its call: the reply socket's
// other end is closed), the open is ended too, so that it never becomes a peer the guest did not
// make; one that completes as the worker gives up is closed unsent, a peer for that instant.

// Ends a parked open: delivered to its thread alone, with a handler and no SA_RESTART.
#define FIFO_OPEN_CANCEL (SIGRTMIN + 4)

typedef struct {
    int reply;  // the request's reply socket, a duplicate this job owns
    int dir;    // the directory, a duplicate this job owns
    int flags;
    mode_t mode;
    char name[256];
    int done[2]; // a pipe whose write end the opener closes last, when it is done with the job
    _Atomic pid_t opener_tid; // 0 until the opener runs; signalled by tgkill, which the instance's
                              // filter allows where the C library's pthread_kill uses tkill
    _Atomic int cancelled;
} FifoOpen;

static void fifo_open_cancelled(int signal) { (void)signal; }

static void install_fifo_open_cancel(void) {
    struct sigaction action = {.sa_handler = fifo_open_cancelled}; // no SA_RESTART: the open ends
    sigemptyset(&action.sa_mask);
    sigaction(FIFO_OPEN_CANCEL, &action, NULL);
}

// Whether an open of `name` in `dir` with `flags` can wait for a peer: a FIFO's, but O_RDWR and
// O_NONBLOCK, which never wait. A guest that swaps a FIFO in after this look only holds up its own
// instance's broker.
static int open_may_wait(int dir, const char *name, int flags) {
    if ((flags & (O_NONBLOCK | O_PATH | O_DIRECTORY)) || (flags & O_ACCMODE) == O_RDWR) return 0;
    struct stat status;
    return !fstatat(dir, name, &status, AT_SYMLINK_NOFOLLOW) && S_ISFIFO(status.st_mode);
}

static void fifo_open_free(FifoOpen *job) {
    close(job->reply);
    close(job->dir);
    close(job->done[0]);
    free(job);
}

static void *open_fifo(void *argument) {
    FifoOpen *job = argument;
    atomic_store(&job->opener_tid, (pid_t)gettid());
    sigset_t cancel;
    sigemptyset(&cancel);
    sigaddset(&cancel, FIFO_OPEN_CANCEL);
    pthread_sigmask(SIG_UNBLOCK, &cancel, NULL);
    int fd = atomic_load(&job->cancelled) ? (errno = EINTR, -1) : openat(job->dir, job->name, job->flags, job->mode);
    int error = fd < 0 ? errno : 0;
    pthread_sigmask(SIG_BLOCK, &cancel, NULL);
    if (!atomic_load(&job->cancelled)) {
        BrokerIoReply rep;
        memset(&rep, 0, sizeof(rep));
        rep.base.error = fd < 0 ? -error : 0;
        ipc_send(job->reply, &rep, offsetof(BrokerIoReply, data), &fd, fd >= 0, MSG_DONTWAIT);
    }
    if (fd >= 0) close(fd);
    close(job->done[1]);
    return NULL;
}

// The other half of a job, and its owner: waits for the worker to give up or the open to return,
// ends the open in the first case, and frees the job once the opener is done with it (done[1] is
// closed: by the opener's last step, or by open_fifo_later when no opener was started).
static void *watch_fifo_open(void *argument) {
    FifoOpen *job = argument;
    struct pollfd waits[2] = {{.fd = job->done[0], .events = POLLIN}, {.fd = job->reply, .events = POLLIN}};
    for (;;) {
        if (poll(waits, 2, -1) < 0) continue;
        if (waits[0].revents) break;
        if (waits[1].revents) {
            atomic_store(&job->cancelled, 1);
            // Again until the opener is out: the signal may come before it is in its open.
            while (poll(waits, 1, 0) == 0) {
                pid_t tid = atomic_load(&job->opener_tid);
                if (tid) syscall(SYS_tgkill, getpid(), tid, FIFO_OPEN_CANCEL);
                poll(waits, 1, 10);
            }
            break;
        }
    }
    fifo_open_free(job);
    return NULL;
}

// Answers BIO_WAITING on `reply` and starts the open of `name` in `dir` on threads of its own, which
// send its answer there. Returns 0 once the first answer is sent (the second always follows), or -1
// when it could not be (errno set): then the caller answers, and still owns its fds.
static int open_fifo_later(int reply, int dir, const char *name, int flags, mode_t mode) {
    static pthread_once_t cancel_installed = PTHREAD_ONCE_INIT;
    pthread_once(&cancel_installed, install_fifo_open_cancel);
    FifoOpen *job = calloc(1, sizeof(*job));
    if (!job) return -1;
    job->flags = flags;
    job->mode = mode;
    snprintf(job->name, sizeof(job->name), "%s", name);
    job->reply = fcntl(reply, F_DUPFD_CLOEXEC, 0);
    job->dir = fcntl(dir, F_DUPFD_CLOEXEC, 0);
    if (job->reply < 0 || job->dir < 0 || pipe2(job->done, O_CLOEXEC)) {
        int error = errno;
        if (job->reply >= 0) close(job->reply);
        if (job->dir >= 0) close(job->dir);
        free(job);
        errno = error;
        return -1;
    }
    // The first answer, before the opener can send the second (bio_exchange).
    BrokerIoReply waiting;
    memset(&waiting, 0, sizeof(waiting));
    waiting.base.error = BIO_WAITING;
    if (ipc_send(job->reply, &waiting, offsetof(BrokerIoReply, data), NULL, 0, MSG_DONTWAIT)) {
        int failed = errno;
        close(job->done[1]);
        fifo_open_free(job);
        errno = failed;
        return -1;
    }
    sigset_t all, previous;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &previous);
    pthread_attr_t attributes;
    pthread_t watcher, opener;
    int watching = 0, error = pthread_attr_init(&attributes);
    if (!error) {
        pthread_attr_setstacksize(&attributes, 64 << 10);
        pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
        error = pthread_create(&watcher, &attributes, watch_fifo_open, job);
        watching = !error;
        if (!error) error = pthread_create(&opener, &attributes, open_fifo, job);
        pthread_attr_destroy(&attributes);
    }
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    if (error) {
        // The first answer is out: the second says why the open was not made.
        BrokerIoReply failed;
        memset(&failed, 0, sizeof(failed));
        failed.base.error = -error;
        ipc_send(job->reply, &failed, offsetof(BrokerIoReply, data), NULL, 0, MSG_DONTWAIT);
        close(job->done[1]); // no opener: the watcher, if any, frees the job now
        if (!watching) fifo_open_free(job);
    }
    return 0;
}

// BIO_FDLOCKS: the "lock:" lines of the sender's own descriptor `number`, from its /proc fdinfo (a
// POSIX lock's owner is the sender's file table, so a copy of the descriptor here would not show
// it). Nothing but the sender's own descriptors, read only: no file is passed or checked (not every
// kernel's fdinfo has an "ino:" to check it by). Their length, or a negative errno: -ENOSPC when
// they do not all fit, so that no lock is left out unseen.
static int sender_fd_locks(int64_t sender, int32_t number, unsigned char *out, size_t cap) {
    if (number < 0) return -LINUX_EBADF;
    char path[64], text[16384];
    snprintf(path, sizeof(path), "/proc/%lld/fdinfo/%d", (long long)sender, (int)number);
    int info = open(path, O_RDONLY | O_CLOEXEC);
    if (info < 0) return errno == ENOENT ? -LINUX_EBADF : linux_error(errno);
    size_t size = 0;
    int failed = 0;
    while (size < sizeof(text) - 1) {
        ssize_t got = read(info, text + size, sizeof(text) - 1 - size);
        if (got < 0 && errno == EINTR) continue;
        if (got < 0) failed = errno;
        if (got <= 0) break;
        size += (size_t)got;
    }
    char extra;
    int whole = size < sizeof(text) - 1 || read(info, &extra, 1) == 0;
    close(info);
    if (failed) return linux_error(failed);
    if (!whole) return -LINUX_ENOSPC;
    text[size] = 0;
    size_t length = 0;
    for (char *line = text; *line;) {
        char *end = strchr(line, '\n');
        size_t span = end ? (size_t)(end - line) + 1 : strlen(line);
        if (!strncmp(line, "lock:", 5)) {
            if (length + span > cap) return -LINUX_ENOSPC;
            memcpy(out + length, line, span);
            length += span;
        }
        line += span;
    }
    return (int)length;
}

// BIO_PAGEMAP: `count` of the sender's own /proc pagemap entries from page `first`, with nothing
// but their flags (bits 55 to 63: present, swapped, a file's or shared page, soft-dirty, exclusive);
// never a frame number. Their bytes' length, or a negative errno.
static int sender_pagemap(int64_t sender, uint64_t first, int32_t count, unsigned char *out, size_t cap) {
    enum { FLAG_BITS = 55 };
    if (count <= 0 || (size_t)count > cap / sizeof(uint64_t) || first > UINT64_MAX / sizeof(uint64_t))
        return -LINUX_EINVAL;
    char path[64];
    snprintf(path, sizeof(path), "/proc/%lld/pagemap", (long long)sender);
    int map = open(path, O_RDONLY | O_CLOEXEC);
    if (map < 0) return linux_error(errno);
    uint64_t entries[512];
    size_t bytes = (size_t)count * sizeof(uint64_t);
    ssize_t got;
    do got = pread(map, entries, bytes, (off_t)(first * sizeof(uint64_t)));
    while (got < 0 && errno == EINTR);
    int failed = got < 0 ? errno : 0;
    close(map);
    if (failed) return linux_error(failed);
    if ((size_t)got != bytes) return -LINUX_EIO;
    for (int32_t i = 0; i < count; ++i) entries[i] &= ~((UINT64_C(1) << FLAG_BITS) - 1);
    memcpy(out, entries, bytes);
    return (int)bytes;
}

// ---- Translations kept for later instances (refactor/30-persistent-translations.md, section 4) -----
//
// The directory is the broker's: a worker in its sandbox has no path into the state directory
// (enter_linux_sandbox), and opens nothing there itself. The instance's first process names its file
// once, before it runs anything, and then reads that file and writes a new one through descriptors
// the broker gives it; the broker renames, touches, and holds the directory to its budget.

enum { CACHE_NAME_BYTES = 16, CACHE_ROOM_MARGIN = 64 };

// One file of each LinuxBrokerCacheFile. In the directory a file's name starts with the build that
// keeps it (cache_build): the files of other builds are known by their names and go
// (posix_cache_directory_trim), as no build takes another's.
typedef struct {
    char name[CACHE_NAME_BYTES + 1];           // the file pid 1 named, "" before it did
    char file[2 * CACHE_NAME_BYTES + 2];       // its name in the directory: the build's, "-", name
    char temporary[2 * CACHE_NAME_BYTES + 32]; // the one it writes, "" when none is open
    uint64_t room;                             // the budget its writer was told (ROOM), 0 before
    int found;                                 // OPEN found a file: the one with these numbers
    dev_t device;
    ino_t inode;
    int claimed, claim; // CLAIM was granted; the file found, locked until it is replaced (-1: none was)
} BrokerCacheFile;

static struct {
    char directory[4096]; // "": nothing is kept
    uint64_t budget;      // the directory's fixed budget; 0: from its disk
    char build[CACHE_NAME_BYTES + 2]; // this executable's identity, 16 hexadecimal digits, and "-"
    BrokerCacheFile files[LINUX_BROKER_CACHE_FILES];
} cache;

void linux_broker_set_translation_cache(const char *directory, uint64_t budget) {
    if (directory && strlen(directory) < sizeof(cache.directory)) strcpy(cache.directory, directory);
    else cache.directory[0] = 0;
    cache.budget = budget;
}

// The build's part of a file's name: the identity of the executable this process runs, which is the
// workers' too (a translation is of the build that made it: what the engines put in their files'
// heads). 0, or -1 when the executable cannot be told.
static int cache_build(void) {
    if (cache.build[0]) return 0;
    struct stat status;
    if (stat("/proc/self/exe", &status)) return -1;
    uint64_t words[5] = {(uint64_t)status.st_dev, (uint64_t)status.st_ino, (uint64_t)status.st_size,
                         (uint64_t)status.st_mtim.tv_sec * UINT64_C(1000000000) + (uint64_t)status.st_mtim.tv_nsec,
                         (uint64_t)status.st_ctim.tv_sec * UINT64_C(1000000000) + (uint64_t)status.st_ctim.tv_nsec};
    uint64_t hash = UINT64_C(0xcbf29ce484222325);
    for (size_t i = 0; i < sizeof(words); ++i) { // the words' bytes, lowest first
        hash ^= (words[i / 8] >> (8 * (i % 8))) & 0xffu;
        hash *= UINT64_C(0x100000001b3);
    }
    snprintf(cache.build, sizeof(cache.build), "%016llx-", (unsigned long long)hash);
    return 0;
}

// Makes `path` a directory, with the ones it is in: 0, or -1.
static int make_directories(char *path) {
    for (char *slash = path + 1; *slash; ++slash) {
        if (*slash != '/') continue;
        *slash = 0;
        int error = mkdir(path, 0700) && errno != EEXIST;
        *slash = '/';
        if (error) return -1;
    }
    return mkdir(path, 0700) && errno != EEXIST ? -1 : 0;
}

static int cache_name_valid(const char *name, size_t length) {
    if (length != CACHE_NAME_BYTES) return 0;
    for (size_t i = 0; i < length; ++i)
        if (!((name[i] >= '0' && name[i] <= '9') || (name[i] >= 'a' && name[i] <= 'f'))) return 0;
    return 1;
}

// CLAIM: the lock (flock) on the file OPEN found is the right to put another in its place. It is the
// file's, not the name's, so who comes once it was replaced sees that by the name. Where none was
// found there is nothing to lock: each of several first instances may write one, until one is there.
static int cache_claim(int directory, BrokerCacheFile *file) {
    if (file->claimed) return 0;
    int fd = openat(directory, file->file, O_RDONLY | O_NOFOLLOW | O_CLOEXEC), error = 0;
    struct stat status;
    if (fd < 0) {
        if (errno != ENOENT) return -errno; // gone, with the directory's budget: as if none was found
    } else if (flock(fd, LOCK_EX | LOCK_NB) && errno == EWOULDBLOCK) {
        error = -EBUSY;
    } else if (!file->found || fstatat(directory, file->file, &status, AT_SYMLINK_NOFOLLOW) ||
               status.st_dev != file->device || status.st_ino != file->inode) {
        error = -ESTALE; // looked at with the lock held: who had it before may have replaced the file
    }
    if (error) {
        close(fd);
        return error;
    }
    file->claimed = 1;
    file->claim = fd;
    return 0;
}

static void cache_unclaim(BrokerCacheFile *file) {
    if (file->claimed && file->claim >= 0) close(file->claim);
    file->claimed = 0;
}

// One step of LinuxBrokerCache for the instance's first process: 0 (with a descriptor in *out for
// OPEN and WRITE), or a negative errno.
static int cache_serve(LinuxBrokerCache step, uint32_t which, const char *name, size_t length, int *out,
                       uint64_t *room) {
    *out = -1;
    *room = 0;
    if (which >= LINUX_BROKER_CACHE_FILES) return -EINVAL;
    if (!cache.directory[0] || cache_build()) return -ENOENT;
    BrokerCacheFile *file = &cache.files[which];
    if (step == LINUX_BROKER_CACHE_OPEN) {
        if (file->name[0]) return -EPERM; // named once, before the guest ran
        if (!name || !cache_name_valid(name, length)) return -EINVAL;
        for (unsigned i = 0; i < LINUX_BROKER_CACHE_FILES; ++i)
            if (!strncmp(cache.files[i].name, name, length) && !cache.files[i].name[length]) return -EEXIST;
        memcpy(file->name, name, length);
        file->name[length] = 0;
        // Made aside, then copied: GCC's -Wrestrict cannot tell the parts of `cache` apart.
        char named[sizeof(file->file)];
        snprintf(named, sizeof(named), "%s%.*s", cache.build, (int)length, name);
        memcpy(file->file, named, sizeof(named));
    } else if (!file->name[0]) {
        return -EPERM;
    }
    char path[sizeof(cache.directory)];
    strcpy(path, cache.directory);
    if (make_directories(path)) return -errno;
    int directory = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory < 0) return -errno;
    int error = 0;
    switch (step) {
    case LINUX_BROKER_CACHE_OPEN:
        *out = openat(directory, file->file, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (*out < 0) {
            error = -errno;
        } else {
            struct stat status;
            file->found = !fstat(*out, &status);
            if (file->found) {
                file->device = status.st_dev;
                file->inode = status.st_ino;
            }
        }
        break;
    case LINUX_BROKER_CACHE_TAKEN:
        // Taken now: the least recently taken go first (posix_cache_directory_trim).
        if (utimensat(directory, file->file, NULL, AT_SYMLINK_NOFOLLOW)) error = -errno;
        break;
    case LINUX_BROKER_CACHE_REFUSED:
        // Not one this build can take: it never will.
        if (unlinkat(directory, file->file, 0)) error = -errno;
        break;
    case LINUX_BROKER_CACHE_CLAIM:
        error = cache_claim(directory, file);
        break;
    case LINUX_BROKER_CACHE_WRITE:
        if (file->temporary[0]) unlinkat(directory, file->temporary, 0);
        {
            // Made aside, then copied: GCC's -Wrestrict cannot tell the two arrays of `file` apart.
            char temporary[sizeof(file->temporary)];
            snprintf(temporary, sizeof(temporary), "%s.tmp.%ld", file->file, (long)getpid());
            memcpy(file->temporary, temporary, sizeof(temporary));
        }
        unlinkat(directory, file->temporary, 0); // one an instance of this pid left
        *out = openat(directory, file->temporary, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (*out < 0) {
            error = -errno;
            file->temporary[0] = 0;
        }
        break;
    case LINUX_BROKER_CACHE_KEEP:
        // Renamed whole, or not at all: a reader sees an old file, a new one, or none.
        if (!file->temporary[0]) error = -EPERM;
        else if (renameat(directory, file->temporary, directory, file->file)) error = -errno;
        if (error && file->temporary[0]) unlinkat(directory, file->temporary, 0);
        file->temporary[0] = 0;
        // The directory held to its budget, which this file alone may be over: then it goes too.
        // The budget is the one the writer was told and wrote within: the disk's free room is not
        // what it was then (the file this one replaces is still mapped, so still on the disk).
        if (!error && posix_cache_directory_trim(directory, file->file, file->room ? file->room : cache.budget,
                                                 cache.build))
            error = -EFBIG;
        cache_unclaim(file);
        break;
    case LINUX_BROKER_CACHE_ROOM:
        // What the directory may take once the file to be written has replaced this instance's.
        // The writer is told a little less: a file takes more on the disk than its bytes (whole
        // blocks, and the file system's own for where they are), and the budget is of the disk.
        file->room = posix_cache_directory_budget(directory, cache.budget, file->file);
        *room = file->room - file->room / CACHE_ROOM_MARGIN;
        break;
    case LINUX_BROKER_CACHE_DISCARD:
    case LINUX_BROKER_CACHE_DROP:
        if (file->temporary[0]) unlinkat(directory, file->temporary, 0);
        file->temporary[0] = 0;
        if (step == LINUX_BROKER_CACHE_DROP) unlinkat(directory, file->file, 0);
        cache_unclaim(file);
        break;
    default:
        error = -EINVAL;
    }
    close(directory);
    return error;
}

// A temporary file pid 1 did not finish (it ended without saying): it goes with the instance.
static void cache_abandon(void) {
    int unused;
    uint64_t room;
    for (uint32_t which = 0; which < LINUX_BROKER_CACHE_FILES; ++which)
        if (cache.files[which].temporary[0]) cache_serve(LINUX_BROKER_CACHE_DISCARD, which, NULL, 0, &unused, &room);
}

// The step, with what LINUX_BROKER_CACHE_ROOM answers in *room.
static int cache_step(LinuxBrokerCache step, LinuxBrokerCacheFile which, const char *name, uint64_t *room) {
    int fd = -1;
    size_t length = name ? strlen(name) : 0;
    *room = 0;
    if (channel < 0) {
        // No broker process (several guest processes in this host process): the worker's own.
        int error = cache_serve(step, (uint32_t)which, name, length, &fd, room);
        if (error) {
            errno = -error;
            return -1;
        }
    } else {
        // Only ROOM's reply has data: the budget.
        BrokerIoReply reply;
        int asks = step == LINUX_BROKER_CACHE_ROOM;
        if (bio_call(BIO_CACHE, (int32_t)step, (uint32_t)which, 0, name, length, NULL, 0, NULL, 0,
                     asks ? &reply : NULL, asks ? offsetof(BrokerIoReply, data) + sizeof(*room) : 0, &fd))
            return -1;
        if (asks && reply.data_len == sizeof(*room)) memcpy(room, reply.data, sizeof(*room));
    }
    return step == LINUX_BROKER_CACHE_OPEN || step == LINUX_BROKER_CACHE_WRITE ? fd : 0;
}

int linux_broker_cache(LinuxBrokerCache step, LinuxBrokerCacheFile which, const char *name) {
    uint64_t room;
    return cache_step(step, which, name, &room);
}

uint64_t linux_broker_cache_room(LinuxBrokerCacheFile which) {
    uint64_t room = 0;
    return cache_step(LINUX_BROKER_CACHE_ROOM, which, NULL, &room) ? 0 : room;
}

// BIO_XATTR: a guest's extended attribute of the file `name` in the directory fds[1] the worker holds
// ("." that file itself; BIO_XATTR_DESCRIPTOR: by its own f* calls alone), never through a symbolic
// link but ".", never one of vmia's own (user.vmia.*: the owner record, the probe, Darwin's flags
// and labels), whatever core/ asked, and never changed on a read-only mount. A set's value larger
// than BIO_XATTR_INLINE is in the regular file fds[2]; what is read or listed goes back in the
// reply's data, or in a memfd (*out_fd) where it is larger. 0, or a negative Linux errno.
static int serve_xattr(const BrokerIoRequest *req, const char *name, const unsigned char *d2, const int *fds,
                       size_t count, BrokerIoReply *rep, int *out_fd) {
    KernelXattrOperation op = (KernelXattrOperation)req->arg1;
    uint32_t mode = req->arg2;
    int in_file = (mode & BIO_XATTR_IN_FILE) != 0;
    if (req->arg1 < KXATTR_SET || req->arg1 > KXATTR_REMOVE || req->arg3 < 0 ||
        (mode & ~(uint32_t)(BIO_XATTR_FLAGS | BIO_XATTR_DESCRIPTOR | BIO_XATTR_IN_FILE)) ||
        ((mode & BIO_XATTR_FLAGS) && op != KXATTR_SET) || (in_file && (op != KXATTR_SET || count < 3)) ||
        ((mode & BIO_XATTR_DESCRIPTOR) && strcmp(name, ".")))
        return -LINUX_EINVAL;
    size_t size = (size_t)req->arg3;
    if (size > KXATTR_VALUE_MAX) {
        if (op == KXATTR_SET) return -LINUX_E2BIG;
        size = KXATTR_VALUE_MAX;
    }
    char attribute[KXATTR_NAME_MAX + 1] = "";
    const unsigned char *inline_value = NULL;
    if (op == KXATTR_LIST) {
        if (req->len2) return -LINUX_EINVAL;
    } else {
        size_t length = strnlen((const char *)d2, req->len2);
        int inline_set = op == KXATTR_SET && !in_file;
        if (!length || length > KXATTR_NAME_MAX) return -LINUX_ERANGE;
        if (inline_set ? length + 1 + size != req->len2 : length != req->len2) return -LINUX_EINVAL;
        memcpy(attribute, d2, length);
        attribute[length] = 0;
        if (inline_set) inline_value = d2 + length + 1;
        if (host_xattr_is_internal(attribute)) return op == KXATTR_SET ? -LINUX_EPERM : -LINUX_ENODATA;
    }
    if ((op == KXATTR_SET || op == KXATTR_REMOVE) && bio_fd_is_readonly(fds[1])) return -LINUX_EROFS;
    // A list is read whole (Linux's limit) and then filtered, so that its size is the guest's.
    size_t room = op == KXATTR_LIST ? KXATTR_VALUE_MAX : size;
    unsigned char *buffer = room ? malloc(room) : NULL;
    if (room && !buffer) return -LINUX_ENOMEM;
    int err = 0;
    if (inline_value && size) memcpy(buffer, inline_value, size);
    if (in_file) {
        struct stat status;
        if (fstat(fds[2], &status) || !S_ISREG(status.st_mode) || (uint64_t)status.st_size != size ||
            read_whole(fds[2], buffer, size))
            err = -LINUX_EINVAL;
    }
    ssize_t done = 0;
    if (!err) {
        int itself = !strcmp(name, ".");
        done = host_xattr_at(fds[1], (mode & BIO_XATTR_DESCRIPTOR) ? NULL : name, !itself, op, attribute, buffer, room,
                             mode & BIO_XATTR_FLAGS);
        if (done < 0) err = -errno;
    }
    if (!err && op == KXATTR_LIST) {
        size_t kept = 0;
        for (size_t at = 0; at < (size_t)done;) {
            size_t entry = strnlen((const char *)buffer + at, (size_t)done - at) + 1;
            if (at + entry > (size_t)done) break;
            if (!host_xattr_is_internal((const char *)buffer + at)) {
                memmove(buffer + kept, buffer + at, entry);
                kept += entry;
            }
            at += entry;
        }
        done = (ssize_t)kept;
        if (size && kept > size) err = -LINUX_ERANGE;
    }
    if (!err && (op == KXATTR_GET || op == KXATTR_LIST)) {
        // A size query (size 0) has the size alone.
        rep->data_len = (uint32_t)done;
        int sends = size && done;
        if (sends && (size_t)done <= sizeof(rep->data)) {
            memcpy(rep->data, buffer, (size_t)done);
        } else if (sends && (*out_fd = bytes_in_memfd(buffer, (size_t)done)) < 0) {
            err = -errno;
            rep->data_len = 0;
        }
    }
    free(buffer);
    return err;
}

static int serve_internal_xattr(const BrokerIoRequest *req, const char *name, const unsigned char *d2, const int *fds,
                                BrokerIoReply *rep) {
    if (strcmp(name, ".")) return -LINUX_EINVAL;
    KernelXattrOperation op = (KernelXattrOperation)req->arg1;
    if ((op != KXATTR_GET && op != KXATTR_SET && op != KXATTR_REMOVE) || req->arg3 < 0 || req->arg3 > 256)
        return -LINUX_EINVAL;
    size_t size = (size_t)req->arg3;
    size_t len = strnlen((const char *)d2, req->len2);
    if (!len || len > KXATTR_NAME_MAX) return -LINUX_EINVAL;
    if (op == KXATTR_SET ? len + 1 + size != req->len2 : len != req->len2) return -LINUX_EINVAL;
    char attribute[KXATTR_NAME_MAX + 1];
    memcpy(attribute, d2, len);
    attribute[len] = 0;
    if (strcmp(attribute, "user.vmia.dirflags") && strcmp(attribute, "user.vmia.rootless")) return -LINUX_EPERM;
    if ((op == KXATTR_SET || op == KXATTR_REMOVE) && bio_fd_is_readonly(fds[1])) return -LINUX_EROFS;
    unsigned char buf[256];
    if (op == KXATTR_SET && size) memcpy(buf, d2 + len + 1, size);
    ssize_t done = host_xattr_at(fds[1], ".", 0, op, attribute, size ? buf : NULL, size, 0);
    if (done < 0) return -errno;
    if (op == KXATTR_GET) {
        if ((size_t)done > sizeof(rep->data)) return -LINUX_ERANGE;
        if (size && done) memcpy(rep->data, buf, (size_t)done);
        rep->data_len = (uint32_t)done;
    }
    return 0;
}

static void serve_broker_io(int64_t sender, const unsigned char *msg, size_t size, const int *fds, size_t count) {
    BrokerIoReply rep;
    int out_fd = -1;
    size_t rep_size = offsetof(BrokerIoReply, data);
    if (member(NULL, sender) || size < sizeof(BrokerIoRequest)) {
        memset(&rep, 0, rep_size);
        rep.base.error = -LINUX_EPERM;
        goto send;
    }
    BrokerIoRequest req;
    memcpy(&req, msg, sizeof(req));
    if (req.subop == BIO_FSTATAT) rep_size = offsetof(BrokerIoReply, data) + sizeof(struct stat);
    else if (req.subop == BIO_READLINKAT || req.subop == BIO_FDPATH || req.subop == BIO_OWNER ||
             req.subop == BIO_FDLOCKS || req.subop == BIO_PAGEMAP || req.subop == BIO_HELD || req.subop == BIO_XATTR ||
             req.subop == BIO_INTERNAL_XATTR)
        rep_size = sizeof(rep);
    else if (req.subop == BIO_CACHE && req.arg1 == LINUX_BROKER_CACHE_ROOM)
        rep_size = offsetof(BrokerIoReply, data) + sizeof(uint64_t);
    memset(&rep, 0, rep_size);
    if (sizeof(req) + req.len1 + req.len2 != size) {
        rep.base.error = -LINUX_EINVAL;
        goto send;
    }
    const unsigned char *d1 = msg + sizeof(req);
    const unsigned char *d2 = d1 + req.len1;
    char n1[256], n2[256];
    if (req.subop != BIO_SOCKET && req.subop != BIO_FDPATH && req.subop != BIO_REGDIR && req.subop != BIO_FCHMOD &&
        req.subop != BIO_FDLOCKS && req.subop != BIO_PAGEMAP && req.subop != BIO_HELD && req.subop != BIO_SERIAL &&
        req.subop != BIO_CACHE && req.subop != BIO_REOPEN) {
        int has_dir_handle = req.subop == BIO_OPENAT && req.arg3 > 0 &&
                             (uint32_t)req.arg3 <= atomic_load_explicit(&broker.dir_count, memory_order_acquire) &&
                             atomic_load_explicit(&broker.dir_fds[req.arg3], memory_order_acquire) >= 0;
        if ((count < 2 && !has_dir_handle) || count < 1 || !valid_component((const char *)d1, req.len1)) {
            rep.base.error = -LINUX_EACCES;
            goto send;
        }
        memcpy(n1, d1, req.len1);
        n1[req.len1] = '\0';
    }
    int err = 0;
    switch (req.subop) {
    case BIO_OPENAT: {
        int dir = count >= 2 ? fds[1] : atomic_load_explicit(&broker.dir_fds[req.arg3], memory_order_acquire);
        int dir_ro = count >= 2 ? bio_fd_is_readonly(dir)
                                : (int)atomic_load_explicit(&broker.dir_ro[req.arg3], memory_order_acquire);
        int fl = req.arg1 | O_CLOEXEC;
        if (!(req.len1 == 1 && n1[0] == '.')) fl |= O_NOFOLLOW;
        int wants_write = (fl & (O_WRONLY | O_RDWR | O_CREAT | O_TRUNC | O_APPEND)) != 0;
        if (wants_write && dir_ro) {
            err = -LINUX_EROFS;
        } else if (open_may_wait(dir, n1, fl)) {
            if (!open_fifo_later(fds[0], dir, n1, fl, (mode_t)(req.arg2 & HOST_FILE_PERMISSIONS))) return; // answered there
            err = -errno;
        } else {
            out_fd = openat(dir, n1, fl, (mode_t)(req.arg2 & HOST_FILE_PERMISSIONS));
            if (out_fd < 0) err = -errno;
        }
        break;
    }
    case BIO_OWNER: {
        // vmia's one attribute of a file in a directory the worker holds (core/fd/owner.h), or the
        // file's stat: never another attribute, never through a symbolic link (but "." is the file
        // the worker holds), never written on a read-only mount. HOST_OWNER_PROBE writes nothing.
        int itself = req.len1 == 1 && n1[0] == '.';
        HostOwnerOp op = (HostOwnerOp)req.arg1;
        int changes = op == HOST_OWNER_SET || op == HOST_OWNER_REMOVE;
        unsigned char value[KERNEL_OWNER_MAX];
        if (req.arg1 < HOST_OWNER_STAT || req.arg1 > HOST_OWNER_PROBE || req.arg3 < 0 ||
            (op == HOST_OWNER_SET ? req.len2 > sizeof(value) : req.len2 != 0)) {
            err = -LINUX_EINVAL;
        } else if (changes && bio_fd_is_readonly(fds[1])) {
            err = -LINUX_EROFS;
        } else {
            size_t room = (size_t)req.arg3 < sizeof(rep.data) ? (size_t)req.arg3 : sizeof(rep.data);
            if (op == HOST_OWNER_SET) memcpy(value, d2, req.len2);
            ssize_t done = op == HOST_OWNER_SET ? host_owner_attribute(fds[1], n1, !itself, op, value, req.len2)
                                                : host_owner_attribute(fds[1], n1, !itself, op, rep.data, room);
            if (done < 0) err = -errno;
            else if (!changes) rep.data_len = (uint32_t)done;
        }
        break;
    }
    case BIO_XATTR:
        err = serve_xattr(&req, n1, d2, fds, count, &rep, &out_fd);
        break;
    case BIO_INTERNAL_XATTR:
        err = serve_internal_xattr(&req, n1, d2, fds, &rep);
        break;
    case BIO_FSTATAT: {
        struct stat st;
        if (fstatat(fds[1], n1, &st, AT_SYMLINK_NOFOLLOW)) {
            err = -errno;
        } else {
            memcpy(rep.data, &st, sizeof(st));
            rep.data_len = (uint32_t)sizeof(st);
        }
        break;
    }
    case BIO_READLINKAT: {
        ssize_t n = readlinkat(fds[1], n1, (char *)rep.data, sizeof(rep.data));
        if (n < 0) err = -errno;
        else rep.data_len = (uint32_t)n;
        break;
    }
    case BIO_MKDIRAT:
        if (bio_fd_is_readonly(fds[1])) err = -LINUX_EROFS;
        else if (mkdirat(fds[1], n1, (mode_t)(req.arg2 & HOST_FILE_PERMISSIONS))) err = -errno;
        break;
    case BIO_MKNODAT:
        if (bio_fd_is_readonly(fds[1])) err = -LINUX_EROFS;
        else if (!S_ISFIFO(req.arg2) && !S_ISSOCK(req.arg2)) err = -LINUX_EPERM;
        else if (mknodat(fds[1], n1, (mode_t)(req.arg2 & (S_IFMT | HOST_FILE_PERMISSIONS)), 0)) err = -errno;
        break;
    case BIO_UNLINKAT:
        if (bio_fd_is_readonly(fds[1])) err = -LINUX_EROFS;
        else if (unlinkat(fds[1], n1, req.arg1 & AT_REMOVEDIR)) err = -errno;
        break;
    case BIO_FCHMODAT:
        if (bio_fd_is_readonly(fds[1])) err = -LINUX_EROFS;
        else if (fchmodat(fds[1], n1, (mode_t)(req.arg2 & HOST_FILE_PERMISSIONS), AT_SYMLINK_NOFOLLOW)) err = -errno;
        break;
    case BIO_UTIMENSAT: {
        struct timespec ts[2];
        if (req.len2 != sizeof(ts)) {
            err = -LINUX_EINVAL;
        } else if (bio_fd_is_readonly(fds[1])) {
            err = -LINUX_EROFS;
        } else {
            memcpy(ts, d2, sizeof(ts));
            // ".": the file the worker holds itself (futimens), as a directory's "." is.
            int itself = req.len1 == 1 && n1[0] == '.';
            if (itself ? futimens(fds[1], ts) : utimensat(fds[1], n1, ts, AT_SYMLINK_NOFOLLOW)) err = -errno;
        }
        break;
    }
    case BIO_SYMLINKAT: {
        char target[4097];
        if (!req.len2 || req.len2 >= sizeof(target)) {
            err = -LINUX_EINVAL;
        } else if (bio_fd_is_readonly(fds[1])) {
            err = -LINUX_EROFS;
        } else {
            memcpy(target, d2, req.len2);
            target[req.len2] = '\0';
            if (!target[0]) err = -LINUX_EINVAL;
            else if (symlinkat(target, fds[1], n1)) err = -errno;
        }
        break;
    }
    case BIO_RENAMEAT2:
        if (count < 3 || !valid_component((const char *)d2, req.len2)) {
            err = -LINUX_EACCES;
        } else if (bio_fd_is_readonly(fds[1]) || bio_fd_is_readonly(fds[2])) {
            err = -LINUX_EROFS;
        } else {
            memcpy(n2, d2, req.len2);
            n2[req.len2] = '\0';
            unsigned rflags = req.arg2 & 3u; // RENAME_NOREPLACE | RENAME_EXCHANGE
            if (rflags) {
#ifdef SYS_renameat2
                if (syscall(SYS_renameat2, fds[1], n1, fds[2], n2, rflags)) err = -errno;
#else
                err = -LINUX_ENOSYS;
#endif
            } else if (renameat(fds[1], n1, fds[2], n2)) {
                err = -errno;
            }
        }
        break;
    case BIO_LINKAT:
        if (count < 3 || !valid_component((const char *)d2, req.len2)) {
            err = -LINUX_EACCES;
        } else if (bio_fd_is_readonly(fds[1]) || bio_fd_is_readonly(fds[2])) {
            err = -LINUX_EROFS;
        } else {
            memcpy(n2, d2, req.len2);
            n2[req.len2] = '\0';
            // Never pass AT_SYMLINK_FOLLOW: prevents hard-linking host files via symlinks.
            if (linkat(fds[1], n1, fds[2], n2, 0)) err = -errno;
        }
        break;
    case BIO_SOCKET: {
        int dom = req.arg1;
        int base_type = (int)(req.arg2 & ~(unsigned)(SOCK_NONBLOCK | SOCK_CLOEXEC));
        int proto = req.arg3;
        int proto_ok = (proto == 0) || (base_type == SOCK_STREAM && proto == IPPROTO_TCP) ||
                       (base_type == SOCK_DGRAM && proto == IPPROTO_UDP);
        if (broker.deny_net) {
            err = -LINUX_EACCES;
        } else if (dom != AF_INET && dom != AF_INET6) {
            err = -LINUX_EAFNOSUPPORT;
        } else if ((base_type != SOCK_STREAM && base_type != SOCK_DGRAM) || !proto_ok) {
            err = -LINUX_EPERM;
        } else {
            int stype = (int)(req.arg2 & (unsigned)(SOCK_STREAM | SOCK_DGRAM | SOCK_NONBLOCK)) | SOCK_CLOEXEC;
            out_fd = socket(dom, stype, proto);
            if (out_fd < 0) err = -errno;
        }
        break;
    }
    case BIO_REOPEN: {
        // A new open of a regular file or a pipe the worker holds, as a magic link's open does
        // (host_file_set_reopen_broker): never a creation, never writable on a read-only mount.
        struct stat st;
        int fl = (req.arg1 & (O_ACCMODE | O_APPEND | O_NONBLOCK | O_TRUNC | O_SYNC | O_DSYNC | O_DIRECT | O_NOATIME)) |
                 O_CLOEXEC | O_NOCTTY;
        int wants_write = (fl & O_ACCMODE) != O_RDONLY || (fl & (O_TRUNC | O_APPEND));
        if (count < 2 || fstat(fds[1], &st)) {
            err = -LINUX_EBADF;
        } else if (!S_ISREG(st.st_mode) && !S_ISFIFO(st.st_mode)) {
            err = -LINUX_ENOSYS;
        } else if (wants_write && S_ISREG(st.st_mode) && bio_fd_is_readonly(fds[1])) {
            err = -LINUX_EROFS;
        } else {
            char link[32];
            snprintf(link, sizeof(link), "/proc/self/fd/%d", fds[1]);
            out_fd = open(link, fl);
            if (out_fd < 0) err = -errno;
        }
        break;
    }
    case BIO_FDPATH: {
        if (count < 2) {
            err = -LINUX_EBADF;
        } else {
            char link[32];
            snprintf(link, sizeof(link), "/proc/self/fd/%d", fds[1]);
            ssize_t n = readlink(link, (char *)rep.data, sizeof(rep.data));
            if (n < 0) err = -errno;
            else rep.data_len = (uint32_t)n;
        }
        break;
    }
    case BIO_REGDIR: {
        struct stat st;
        if (count < 2 || fstat(fds[1], &st) || !S_ISDIR(st.st_mode)) {
            err = -LINUX_ENOTDIR;
            break;
        }
        int32_t found = 0;
        for (uint32_t i = 1; i <= broker.dir_count; ++i) {
            if (broker.dir_dev[i] == st.st_dev && broker.dir_ino[i] == st.st_ino) {
                found = (int32_t)i;
                break;
            }
        }
        if (!found) {
            if (broker.dir_count + 1 >= BIO_DIR_TABLE_CAP) {
                err = -LINUX_EMFILE;
                break;
            }
            int dup_fd = fcntl(fds[1], F_DUPFD_CLOEXEC, 0);
            if (dup_fd < 0) {
                err = -errno;
                break;
            }
            uint32_t idx = atomic_load_explicit(&broker.dir_count, memory_order_relaxed) + 1;
            broker.dir_dev[idx] = st.st_dev;
            broker.dir_ino[idx] = st.st_ino;
            atomic_store_explicit(&broker.dir_ro[idx], (uint8_t)bio_fd_is_readonly(dup_fd), memory_order_release);
            atomic_store_explicit(&broker.dir_fds[idx], dup_fd, memory_order_release);
            atomic_store_explicit(&broker.dir_count, idx, memory_order_release);
            found = (int32_t)idx;
        }
        rep.base.handle = found;
        break;
    }
    case BIO_FDLOCKS: {
        // Nothing but its own descriptor's lock lines: read only, a name the broker builds itself.
        int got = req.len1 || req.len2 ? -LINUX_EINVAL : sender_fd_locks(sender, req.arg1, rep.data, sizeof(rep.data));
        if (got < 0) err = got;
        else rep.data_len = (uint32_t)got;
        break;
    }
    case BIO_PAGEMAP: {
        // The sender's own pages' flags: the first page in d1, read only.
        uint64_t first;
        int got = -LINUX_EINVAL;
        if (req.len1 == sizeof(first) && !req.len2) {
            memcpy(&first, d1, sizeof(first));
            got = sender_pagemap(sender, first, req.arg1, rep.data, sizeof(rep.data));
        }
        if (got < 0) err = got;
        else rep.data_len = (uint32_t)got;
        break;
    }
    case BIO_HELD: {
        // The first run of the sender's own pages that it holds: first page and count in d1, read only.
        // The reply: the run, and how many pages were looked at (a bounded part, before Linux 6.7).
        uint64_t range[2], run[3];
        err = -LINUX_EINVAL;
        if (req.len1 == sizeof(range) && !req.len2) {
            memcpy(range, d1, sizeof(range));
            char path[64];
            snprintf(path, sizeof(path), "/proc/%lld/pagemap", (long long)sender);
            int map = open(path, O_RDONLY | O_CLOEXEC);
            err = map < 0 ? linux_error(errno)
                          : linux_pagemap_held(map, range[0], range[1], &run[0], &run[1], &run[2]);
            if (map >= 0) close(map);
        }
        if (!err) {
            memcpy(rep.data, run, sizeof(run));
            rep.data_len = sizeof(run);
        }
        break;
    }
    case BIO_CACHE:
        // The instance's first process alone, and its own file alone (cache_serve).
        if (sender != broker.first || req.len2) {
            err = -LINUX_EPERM;
        } else {
            uint64_t room = 0;
            err = cache_serve((LinuxBrokerCache)req.arg1, req.arg2, (const char *)d1, req.len1, &out_fd, &room);
            if (!err && req.arg1 == LINUX_BROKER_CACHE_ROOM) {
                memcpy(rep.data, &room, sizeof(room));
                rep.data_len = sizeof(room);
            }
        }
        break;
    case BIO_SERIAL: {
        // A port the instance was given (--serial), by its number: never another path.
        int error = req.len1 || req.len2 || req.arg1 <= 0 ? EINVAL
                                                          : host_serial_open(serials, (unsigned)req.arg1, req.arg2, &out_fd);
        if (error) {
            out_fd = -1;
            err = -error;
        }
        break;
    }
    case BIO_LINKFILE: {
        // The file the worker holds gets a name in a directory it holds: a regular file, never on a
        // read-only mount. An unnamed file links only when the host's kernel says it may
        // (I_LINKABLE), as the guest's would.
        struct stat status;
        if (count < 3) err = -LINUX_EBADF;
        else if (bio_fd_is_readonly(fds[1])) err = -LINUX_EROFS;
        else if (fstat(fds[2], &status)) err = -errno;
        else if (!S_ISREG(status.st_mode)) err = -LINUX_EPERM;
        else {
            char link[32];
            snprintf(link, sizeof(link), "/proc/self/fd/%d", fds[2]);
            if (linkat(AT_FDCWD, link, fds[1], n1, AT_SYMLINK_FOLLOW)) err = -errno;
        }
        break;
    }
    case BIO_FCHMOD:
        if (count < 2) err = -LINUX_EBADF;
        else if (bio_fd_is_readonly(fds[1])) err = -LINUX_EROFS;
        else if (host_file_fchmod(fds[1], (unsigned)req.arg2 & HOST_FILE_PERMISSIONS)) err = -errno;
        break;
    default:
        err = -LINUX_ENOSYS;
        break;
    }
    rep.base.error = err;
send:;
    ipc_send(fds[0], &rep, rep_size, &out_fd, out_fd >= 0, MSG_DONTWAIT);
    if (out_fd >= 0) close(out_fd);
}

static int bio_lookup_dir_fd(int32_t handle) {
    if (handle <= 0 || handle >= BIO_DIR_TABLE_CAP) return -1;
    return atomic_load_explicit(&broker.dir_fds[handle], memory_order_acquire);
}

#if defined(SYS_openat2) && !defined(__ANDROID__)
static _Atomic int broker_no_openat2 = 0;
#endif

// In-broker component-by-component walk with O_NOFOLLOW | O_DIRECTORY for platforms without
// SYS_openat2 (Android seccomp, Linux < 5.6). Callers already validate `path` with
// valid_whole_path() (no leading/trailing '/', no empty components, no '.' or '..'), so walking
// from `dir` with O_NOFOLLOW enforces RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS in a single RPC.
static int broker_walk_openat(int dir, const char *path, int flags) {
    int cur = dir;
    const char *p = path;
    for (;;) {
        const char *slash = strchr(p, '/');
        if (!slash) {
            int fd = openat(cur, p, flags | O_NOFOLLOW | O_CLOEXEC, 0);
            int saved = errno;
            if (cur != dir) close(cur);
            errno = saved;
            return fd;
        }
        size_t clen = (size_t)(slash - p);
        if (clen == 0 || clen >= 256) {
            if (cur != dir) close(cur);
            errno = EINVAL;
            return -1;
        }
        char comp[256];
        memcpy(comp, p, clen);
        comp[clen] = '\0';
        int next = openat(cur, comp, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        int saved = errno;
        if (cur != dir) close(cur);
        if (next < 0) {
            errno = saved;
            return -1;
        }
        cur = next;
        p = slash + 1;
    }
}

static int broker_openat2(int dir, const char *path, int flags) {
#if defined(SYS_openat2) && !defined(__ANDROID__)
    if (!atomic_load_explicit(&broker_no_openat2, memory_order_relaxed)) {
        struct {
            uint64_t flags, mode, resolve;
        } how = {
            .flags = (uint64_t)(unsigned)flags,
            .mode = 0,
            .resolve = 0x08 /* RESOLVE_BENEATH */ | 0x04 /* RESOLVE_NO_SYMLINKS */ | 0x02 /* RESOLVE_NO_MAGICLINKS */,
        };
        int fd = (int)syscall(SYS_openat2, dir, path, &how, sizeof(how));
        if (fd >= 0 || errno != ENOSYS) return fd;
        atomic_store_explicit(&broker_no_openat2, 1, memory_order_relaxed);
    }
#endif
    return broker_walk_openat(dir, path, flags);
}

enum { BROKER_OWNER_CACHE_SIZE = 4096 };

typedef struct {
    _Atomic uint32_t seq; // even: consistent, odd: writer active
    uint8_t valid;
    uint8_t olen;
    dev_t dev;
    ino_t ino;
    int64_t csec;
    int64_t cnsec;
    unsigned char data[KERNEL_OWNER_MAX];
} BrokerOwnerEntry;

static BrokerOwnerEntry broker_owner_cache[BROKER_OWNER_CACHE_SIZE];

static uid_t broker_cached_uid(void) {
    static _Atomic int ready;
    static uid_t uid;
    if (!atomic_load_explicit(&ready, memory_order_acquire)) {
        uid = getuid();
        atomic_store_explicit(&ready, 1, memory_order_release);
    }
    return uid;
}

static size_t broker_owner_hash(dev_t dev, ino_t ino) {
    uint64_t h = ((uint64_t)dev * UINT64_C(0x9e3779b185ebca87)) ^ (uint64_t)ino;
    h ^= h >> 33;
    h *= UINT64_C(0xff51afd7ed558ccd);
    h ^= h >> 33;
    return (size_t)(h & (BROKER_OWNER_CACHE_SIZE - 1));
}

// Lock-free seqlock lookup of `user.vmia.owner` keyed by (dev, ino, ctime), which Linux
// automatically advances on setxattr/removexattr/chmod/chown. Returns >=0 (owner byte length,
// 0 = confirmed absent) on hit, or -1 on miss.
static ssize_t broker_owner_cache_get(const struct stat *st, unsigned char *out) {
    BrokerOwnerEntry *e = &broker_owner_cache[broker_owner_hash(st->st_dev, st->st_ino)];
    uint32_t s1 = atomic_load_explicit(&e->seq, memory_order_acquire);
    if (s1 & 1u) return -1;
    uint8_t valid = e->valid;
    uint8_t olen = e->olen;
    dev_t dev = e->dev;
    ino_t ino = e->ino;
    int64_t csec = e->csec;
    int64_t cnsec = e->cnsec;
    if (valid && olen > 0 && olen <= KERNEL_OWNER_MAX) memcpy(out, e->data, olen);
    atomic_thread_fence(memory_order_acquire);
    uint32_t s2 = atomic_load_explicit(&e->seq, memory_order_relaxed);
    if (s1 != s2 || !valid || dev != st->st_dev || ino != st->st_ino ||
        csec != (int64_t)st->st_ctim.tv_sec || cnsec != (int64_t)st->st_ctim.tv_nsec)
        return -1;
    return (ssize_t)olen;
}

static void broker_owner_cache_put(const struct stat *st, const unsigned char *data, size_t olen) {
    if (olen > KERNEL_OWNER_MAX) return;
    BrokerOwnerEntry *e = &broker_owner_cache[broker_owner_hash(st->st_dev, st->st_ino)];
    uint32_t s1 = atomic_load_explicit(&e->seq, memory_order_relaxed);
    if (s1 & 1u) return;
    if (!atomic_compare_exchange_strong_explicit(&e->seq, &s1, s1 + 1u, memory_order_acquire, memory_order_relaxed))
        return;
    e->dev = st->st_dev;
    e->ino = st->st_ino;
    e->csec = (int64_t)st->st_ctim.tv_sec;
    e->cnsec = (int64_t)st->st_ctim.tv_nsec;
    e->olen = (uint8_t)olen;
    if (olen > 0) memcpy(e->data, data, olen);
    e->valid = 1;
    atomic_store_explicit(&e->seq, s1 + 2u, memory_order_release);
}

static int32_t serve_stat_whole(int dir_fd, const char *raw_path, size_t len, int nofollow,
                                unsigned char *out, size_t out_cap, uint32_t *dlen) {
    char path[4096];
    memcpy(path, raw_path, len);
    path[len] = '\0';
    const char *slash = strrchr(path, '/');
    int parent = dir_fd;
    const char *last = path;
    if (slash) {
        char prefix[4096];
        size_t plen = (size_t)(slash - path);
        memcpy(prefix, path, plen);
        prefix[plen] = '\0';
        parent = broker_openat2(dir_fd, prefix, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (parent < 0) return -errno;
        last = slash + 1;
    }
    int32_t err = 0;
    struct stat st;
    if (fstatat(parent, last, &st, AT_SYMLINK_NOFOLLOW)) {
        err = -errno;
    } else if (S_ISLNK(st.st_mode) && !nofollow) {
        ssize_t n = readlinkat(parent, last, (char *)out, out_cap);
        if (n < 0 || (size_t)n >= out_cap) err = -LINUX_ELOOP;
        else {
            *dlen = (uint32_t)n;
            err = 1;
        }
    } else if (sizeof(st) <= out_cap) {
        memcpy(out, &st, sizeof(st));
        *dlen = (uint32_t)sizeof(st);
        if (st.st_uid == broker_cached_uid() && (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode)) &&
            sizeof(st) + KERNEL_OWNER_MAX <= out_cap) {
            ssize_t olen = broker_owner_cache_get(&st, out + sizeof(st));
            if (olen < 0) {
                olen = host_owner_attribute(parent, last, 1, HOST_OWNER_GET, out + sizeof(st), KERNEL_OWNER_MAX);
                if (olen > 0) broker_owner_cache_put(&st, out + sizeof(st), (size_t)olen);
                else if (olen < 0 && (errno == ENODATA || errno == ENOTSUP || errno == EOPNOTSUPP))
                    broker_owner_cache_put(&st, NULL, 0);
            }
            if (olen > 0) *dlen = (uint32_t)(sizeof(st) + (size_t)olen);
        }
    } else {
        err = -LINUX_EIO;
    }
    if (parent != dir_fd) close(parent);
    return err;
}

static void serve_shm_slot(BioShmSlot *slot) {
    // 1. Single-read snapshot of fixed header into broker private stack (prevents Double-Fetch).
    BioShmReq req;
    bio_shm_snapshot(&req, &slot->req, offsetof(BioShmReq, data));
    int32_t err = 0;
    uint32_t dlen = 0;
    unsigned char out[4096];

    if (req.subop == BIO_STAT_WHOLE) {
        if (!req.len1 || req.len1 >= sizeof(req.data) || req.len2 != 0) {
            err = -LINUX_EINVAL;
            goto reply;
        }
        bio_shm_snapshot(req.data, slot->req.data, req.len1);
        int fd1 = bio_lookup_dir_fd(req.dir1);
        if (fd1 < 0 || !valid_whole_path((const char *)req.data, req.len1)) {
            err = -LINUX_EACCES;
            goto reply;
        }
        err = serve_stat_whole(fd1, (const char *)req.data, req.len1, req.arg1, out, sizeof(out), &dlen);
        goto reply;
    }

    if (req.len1 > 256 || req.len2 > 3840 || (size_t)req.len1 + req.len2 > sizeof(req.data)) {
        err = -LINUX_EINVAL;
        goto reply;
    }
    if (req.len1 + req.len2) bio_shm_snapshot(req.data, slot->req.data, (size_t)req.len1 + req.len2);

    // From this line on, `slot->req` is NEVER read again — only frozen stack `req`.
    int fd1 = bio_lookup_dir_fd(req.dir1);
    if (fd1 < 0 || !valid_component((const char *)req.data, req.len1)) {
        err = -LINUX_EACCES;
        goto reply;
    }
    char n1[256], n2[256];
    memcpy(n1, req.data, req.len1);
    n1[req.len1] = '\0';
    const unsigned char *d2 = req.data + req.len1;

    switch (req.subop) {
    case BIO_FSTATAT: {
        struct stat st;
        if (fstatat(fd1, n1, &st, AT_SYMLINK_NOFOLLOW)) {
            err = -errno;
        } else {
            memcpy(out, &st, sizeof(st));
            dlen = (uint32_t)sizeof(st);
        }
        break;
    }
    case BIO_READLINKAT: {
        ssize_t n = readlinkat(fd1, n1, (char *)out, sizeof(out));
        if (n < 0) err = -errno;
        else dlen = (uint32_t)n;
        break;
    }
    case BIO_MKDIRAT:
        if (bio_dir_handle_is_readonly(req.dir1)) err = -LINUX_EROFS;
        else if (mkdirat(fd1, n1, (mode_t)(req.arg2 & HOST_FILE_PERMISSIONS))) err = -errno;
        break;
    case BIO_MKNODAT:
        if (bio_dir_handle_is_readonly(req.dir1)) err = -LINUX_EROFS;
        else if (!S_ISFIFO(req.arg2) && !S_ISSOCK(req.arg2)) err = -LINUX_EPERM;
        else if (mknodat(fd1, n1, (mode_t)(req.arg2 & (S_IFMT | HOST_FILE_PERMISSIONS)), 0)) err = -errno;
        break;
    case BIO_UNLINKAT:
        if (bio_dir_handle_is_readonly(req.dir1)) err = -LINUX_EROFS;
        else if (unlinkat(fd1, n1, req.arg1 & AT_REMOVEDIR)) err = -errno;
        break;
    case BIO_FCHMODAT:
        if (bio_dir_handle_is_readonly(req.dir1)) err = -LINUX_EROFS;
        else if (fchmodat(fd1, n1, (mode_t)(req.arg2 & HOST_FILE_PERMISSIONS), AT_SYMLINK_NOFOLLOW)) err = -errno;
        break;
    case BIO_UTIMENSAT:
        if (req.len2 != sizeof(struct timespec) * 2) {
            err = -LINUX_EINVAL;
        } else if (bio_dir_handle_is_readonly(req.dir1)) {
            err = -LINUX_EROFS;
        } else {
            struct timespec ts[2];
            memcpy(ts, d2, sizeof(ts));
            if (utimensat(fd1, n1, ts, AT_SYMLINK_NOFOLLOW)) err = -errno;
        }
        break;
    case BIO_SYMLINKAT: {
        char target[4096];
        if (!req.len2 || req.len2 >= sizeof(target)) {
            err = -LINUX_EINVAL;
        } else if (bio_dir_handle_is_readonly(req.dir1)) {
            err = -LINUX_EROFS;
        } else {
            memcpy(target, d2, req.len2);
            target[req.len2] = '\0';
            if (!target[0]) err = -LINUX_EINVAL;
            else if (symlinkat(target, fd1, n1)) err = -errno;
        }
        break;
    }
    case BIO_RENAMEAT2: {
        int fd2 = bio_lookup_dir_fd(req.dir2);
        if (fd2 < 0 || !valid_component((const char *)d2, req.len2)) {
            err = -LINUX_EACCES;
        } else if (bio_dir_handle_is_readonly(req.dir1) || bio_dir_handle_is_readonly(req.dir2)) {
            err = -LINUX_EROFS;
        } else {
            memcpy(n2, d2, req.len2);
            n2[req.len2] = '\0';
            unsigned rflags = req.arg2 & 3u; // RENAME_NOREPLACE | RENAME_EXCHANGE
            if (rflags) {
#ifdef SYS_renameat2
                if (syscall(SYS_renameat2, fd1, n1, fd2, n2, rflags)) err = -errno;
#else
                err = -LINUX_ENOSYS;
#endif
            } else if (renameat(fd1, n1, fd2, n2)) {
                err = -errno;
            }
        }
        break;
    }
    case BIO_LINKAT: {
        int fd2 = bio_lookup_dir_fd(req.dir2);
        if (fd2 < 0 || !valid_component((const char *)d2, req.len2)) {
            err = -LINUX_EACCES;
        } else if (bio_dir_handle_is_readonly(req.dir1) || bio_dir_handle_is_readonly(req.dir2)) {
            err = -LINUX_EROFS;
        } else {
            memcpy(n2, d2, req.len2);
            n2[req.len2] = '\0';
            // Never pass AT_SYMLINK_FOLLOW: prevents hard-linking host files via symlinks.
            if (linkat(fd1, n1, fd2, n2, 0)) err = -errno;
        }
        break;
    }
    default:
        err = -LINUX_ENOSYS;
        break;
    }

reply:
    slot->rep.error = err;
    slot->rep.data_len = dlen;
    if (dlen) memcpy(slot->rep.data, out, dlen);
    // Sequentially consistent, as the waiter's side (bio_shm_call): a release store lets the load
    // below pass it (x86-64's store buffer, or the compiler), and the broker then read the waiter's
    // flag as 0 while the waiter, its flag set, still read READY and slept on an answer no one
    // would wake it for (the create-owner-race check in tests/linux/smoke.c hung so).
    atomic_store_explicit(&slot->state, BIO_SLOT_DONE, memory_order_seq_cst);
    if (atomic_load_explicit(&slot->worker_sleeping, memory_order_seq_cst))
        syscall(SYS_futex, &slot->state, FUTEX_WAKE, 1, NULL, NULL, 0);
}

static void *serve_shm_thread(void *argument) {
    BioShm *shm = broker.shm;
    BioShmShard *shard = &shm->shards[(uintptr_t)argument];
    unsigned idle = 0;
    while (!atomic_load_explicit(&shm->shutdown, memory_order_acquire)) {
        int work = 0;
        for (unsigned i = 0; i < BIO_SHM_SLOTS_PER_SHARD; ++i) {
            if (atomic_load_explicit(&shard->slots[i].state, memory_order_acquire) == BIO_SLOT_READY) {
                serve_shm_slot(&shard->slots[i]);
                work = 1;
            }
        }
        if (work) {
            idle = 0;
            continue;
        }
        if (++idle < 200) {
            bio_cpu_pause();
            continue;
        }
        uint32_t db = atomic_load_explicit(&shard->doorbell, memory_order_acquire);
        atomic_store_explicit(&shard->broker_sleeping, 1, memory_order_seq_cst);
        // Re-check once after setting broker_sleeping to eliminate lost wakeups: sequentially
        // consistent loads after the store, as a member's doorbell and its load of broker_sleeping
        // are (bio_shm_call), so that the doorbell a member rang before it read 0 is seen here.
        int any = 0;
        for (unsigned i = 0; i < BIO_SHM_SLOTS_PER_SHARD; ++i)
            if (atomic_load_explicit(&shard->slots[i].state, memory_order_seq_cst) == BIO_SLOT_READY) any = 1;
        if (!any && !atomic_load_explicit(&shm->shutdown, memory_order_acquire) &&
            atomic_load_explicit(&shard->doorbell, memory_order_seq_cst) == db) {
            syscall(SYS_futex, &shard->doorbell, FUTEX_WAIT, db, NULL, NULL, 0);
        }
        atomic_store_explicit(&shard->broker_sleeping, 0, memory_order_relaxed);
        idle = 0;
    }
    return NULL;
}

static void start_shm_thread(void) {
    if (!broker.shm) return;
    sigset_t all, previous;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &previous);
    pthread_attr_t attributes;
    if (!pthread_attr_init(&attributes)) {
        pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
        pthread_attr_setstacksize(&attributes, 256 << 10);
        for (uintptr_t s = 0; s < BIO_SHM_SHARDS; ++s) {
            pthread_t thread;
            (void)pthread_create(&thread, &attributes, serve_shm_thread, (void *)s);
        }
        pthread_attr_destroy(&attributes);
    }
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
}

// Serves one BIO_OPENAT or BIO_OPEN_WHOLE frame on a verified persistent direct stream socket.
// Returns 1 if handled, 0 if no frame ready (EAGAIN), -1 on EOF/protocol error.
static int serve_direct_bio(void *ctx, int fd) {
    (void)ctx;
    uint32_t len = 0;
    size_t got_fds = 0;
    ssize_t n = ipc_receive(fd, &len, sizeof(len), NULL, 0, &got_fds, MSG_DONTWAIT);
    if (n < 0) return errno == EAGAIN || errno == EWOULDBLOCK ? 0 : -1;
    if (n == 0) return -1;
    if ((size_t)n < sizeof(len)) {
        if (posix_direct_read_all(fd, (unsigned char *)&len + n, sizeof(len) - (size_t)n, NULL, 0, NULL)) return -1;
    }
    if (len < sizeof(BrokerIoRequest) || len > sizeof(BrokerIoRequest) + 4096) return -1;
    unsigned char buf[sizeof(BrokerIoRequest) + 4096];
    if (posix_direct_read_all(fd, buf, len, NULL, 0, NULL)) return -1;
    BrokerIoRequest req;
    memcpy(&req, buf, sizeof(req));
    BrokerIoReply rep;
    size_t rep_size = offsetof(BrokerIoReply, data);
    memset(&rep, 0, rep_size);
    int out_fd = -1;
    const char *d1 = (const char *)(buf + sizeof(req));
    int valid_handle = req.arg3 > 0 &&
                       (uint32_t)req.arg3 <= atomic_load_explicit(&broker.dir_count, memory_order_acquire);
    if (req.subop == BIO_OPENAT) {
        if (sizeof(req) + req.len1 != len || req.len2 != 0 || !valid_component(d1, req.len1) || !valid_handle) {
            rep.base.error = -LINUX_EACCES;
        } else {
            int dir = atomic_load_explicit(&broker.dir_fds[req.arg3], memory_order_acquire);
            int dir_ro = (int)atomic_load_explicit(&broker.dir_ro[req.arg3], memory_order_acquire);
            char n1[256];
            memcpy(n1, d1, req.len1);
            n1[req.len1] = '\0';
            int fl = req.arg1 | O_CLOEXEC;
            if (!(req.len1 == 1 && n1[0] == '.')) fl |= O_NOFOLLOW;
            int wants_write = (fl & (O_WRONLY | O_RDWR | O_CREAT | O_TRUNC | O_APPEND)) != 0;
            if (dir < 0) {
                rep.base.error = -LINUX_EBADF;
            } else if (wants_write && dir_ro) {
                rep.base.error = -LINUX_EROFS;
            } else if (open_may_wait(dir, n1, fl)) {
                rep.base.error = BIO_FALLBACK;
            } else {
                out_fd = openat(dir, n1, fl, (mode_t)(req.arg2 & HOST_FILE_PERMISSIONS));
                if (out_fd < 0) rep.base.error = -errno;
            }
        }
    } else if (req.subop == BIO_OPEN_WHOLE) {
        if (sizeof(req) + req.len1 != len || req.len2 != 0 || !valid_whole_path(d1, req.len1) || !valid_handle) {
            rep.base.error = -LINUX_EACCES;
        } else {
            int dir = atomic_load_explicit(&broker.dir_fds[req.arg3], memory_order_acquire);
            int dir_ro = (int)atomic_load_explicit(&broker.dir_ro[req.arg3], memory_order_acquire);
            int fl = req.arg1 | O_CLOEXEC;
            int wants_write = (fl & (O_WRONLY | O_RDWR | O_CREAT | O_TRUNC | O_APPEND)) != 0;
            if (dir < 0) {
                rep.base.error = -LINUX_EBADF;
            } else if (fl & (O_CREAT | O_EXCL)) {
                rep.base.error = -LINUX_ENOSYS;
            } else if (wants_write && dir_ro) {
                rep.base.error = -LINUX_EROFS;
            } else {
                char path[4096];
                memcpy(path, d1, req.len1);
                path[req.len1] = '\0';
                if (fl & (O_NONBLOCK | O_DIRECTORY | O_PATH)) {
                    out_fd = broker_openat2(dir, path, fl);
                    if (out_fd < 0) rep.base.error = -errno;
                } else {
                    out_fd = broker_openat2(dir, path, fl | O_NONBLOCK);
                    if (out_fd < 0) {
                        rep.base.error = errno == ENXIO ? -LINUX_ENOSYS : -errno;
                    } else {
                        struct stat st;
                        if (fstat(out_fd, &st) || S_ISFIFO(st.st_mode) || S_ISCHR(st.st_mode)) {
                            close(out_fd);
                            out_fd = -1;
                            rep.base.error = -LINUX_ENOSYS;
                        } else {
                            int setfl = fl & ~(O_CLOEXEC | O_NOFOLLOW | O_CREAT | O_EXCL | O_TRUNC | O_DIRECTORY | O_NOCTTY);
                            (void)fcntl(out_fd, F_SETFL, setfl);
                        }
                    }
                }
            }
        }
    } else {
        rep.base.error = -LINUX_EACCES;
    }
    int werr = posix_direct_write_all(fd, &rep, rep_size, out_fd >= 0 ? &out_fd : NULL, out_fd >= 0 ? 1 : 0);
    if (out_fd >= 0) close(out_fd);
    return werr ? -1 : 1;
}

static void attach_direct_channel(int64_t sender, int fd) {
    uint32_t ack = 1;
    if (!member(NULL, sender)) {
        unsigned idx = broker.direct_next++ % BIO_DIRECT_SHARDS;
        PosixDirectShard *shard = &broker.direct_shards[idx];
        if (!shard->started) {
            pthread_attr_t attr;
            int has_attr = !pthread_attr_init(&attr);
            if (has_attr) pthread_attr_setstacksize(&attr, 256 << 10);
            (void)posix_direct_shard_start(shard, serve_direct_bio, NULL, has_attr ? &attr : NULL);
            if (has_attr) pthread_attr_destroy(&attr);
        }
        if (shard->started && !posix_direct_shard_attach(shard, fd)) {
            ack = 0;
            (void)posix_direct_write_all(fd, &ack, sizeof(ack), NULL, 0);
            return;
        }
    }
    (void)posix_direct_write_all(fd, &ack, sizeof(ack), NULL, 0);
    close(fd);
}

// One request from the channel: answered on the reply socket that came with it.
static void serve_request(void) {
    unsigned char message[BIO_MAX_PAYLOAD];
    int fds[3];
    size_t count;
    int64_t sender;
    ssize_t size = ipc_receive_from(channel, message, sizeof(message), fds, 3, &count, MSG_DONTWAIT, &sender);
    if (size < 0 || !count) return;
    assert(count <= 3); // ipc_receive_from fills no more than its capacity
    if ((size_t)size >= sizeof(KernelBrokerRequest)) {
        KernelBrokerRequest peek;
        memcpy(&peek, message, sizeof(peek));
        if (peek.magic == KERNEL_BROKER_MAGIC && peek.operation == LINUX_BROKER_IO_DIRECT_ATTACH) {
            attach_direct_channel(sender, fds[0]);
            for (size_t i = 1; i < count; ++i) close(fds[i]);
            return;
        }
        if (peek.magic == KERNEL_BROKER_MAGIC && peek.operation == LINUX_BROKER_IO) {
            serve_broker_io(sender, message, (size_t)size, fds, count);
            for (size_t i = 0; i < count; ++i) close(fds[i]);
            return;
        }
    }
    KernelBrokerReply reply;
    int64_t handle = -1;
    KernelBrokerRequest request;
    KernelObjectId described;
    KernelDialRequest dial;
    int dialing = kernel_dial_request_parse(message, (size_t)size, sender, &described, &dial);
    int sockets = dialing ? 0 : kernel_broker_socket_request(message, (size_t)size, sender, &request);
    if (dialing) {
        reply = (KernelBrokerReply){.error = dialing < 0 ? dialing : kernel_broker_dial(&role, sender, described, &dial),
                                    .handle = -1};
    } else if (sockets) {
        int error = sockets < 0 ? sockets : size != sizeof(request) ? -LINUX_EINVAL : 0;
        int kept = 0;
        if (!error)
            error = kernel_broker_socket(&role, sender, &request, count > 1 ? (uintptr_t)fds[1] : (uintptr_t)-1, &kept,
                                         copy_socket, &handle);
        if (kept) count = 1; // the broker keeps the received descriptor
        reply = (KernelBrokerReply){.error = error, .handle = -1};
    } else {
        kernel_broker_serve(&broker_host, NULL, &role.holds, sender, message, (size_t)size, count > 1 ? fds[1] : -1,
                            &reply, &handle);
    }
    for (size_t i = 1; i < count; ++i) close(fds[i]);
    if (handle >= 0) reply.handle = -1; // the descriptor itself travels with the reply
    int fd = (int)handle;
    ipc_send(fds[0], &reply, sizeof(reply), &fd, fd >= 0, MSG_DONTWAIT);
    if (fd >= 0) close(fd);
    close(fds[0]);
}

static uint64_t time_ns(struct timeval time) {
    return (uint64_t)time.tv_sec * 1000000000 + (uint64_t)time.tv_usec * 1000;
}

// kernel_broker_end_members: a member the table names ends, checked as a request's target is.
static void kill_member(void *context, int64_t host) {
    (void)context;
    int pidfd = broker_pidfd_open((pid_t)host);
    if (pidfd < 0) return;
    if (!member(NULL, host)) syscall(SYS_pidfd_send_signal, pidfd, SIGKILL, NULL, 0);
    close(pidfd);
}

// Somebody asked for the end, with `stop`.
static int stop_asked;

// The instance ends with its first process: every member goes, by its watch first (the watch's
// write end closes), then a kill for each one the table knows, in case one cannot run its watch.
static _Noreturn void end_instance(int status) {
    // Nothing answers at the name from here on.
    posix_control_release(&broker.control->name);
    for (unsigned i = 0; i < BIO_DIRECT_SHARDS; ++i) posix_direct_shard_stop(&broker.direct_shards[i]);
    if (broker.shm) {
        atomic_store_explicit(&broker.shm->shutdown, 1, memory_order_release);
        for (unsigned s = 0; s < BIO_SHM_SHARDS; ++s) {
            atomic_fetch_add_explicit(&broker.shm->shards[s].doorbell, 1, memory_order_seq_cst);
            syscall(SYS_futex, &broker.shm->shards[s].doorbell, FUTEX_WAKE, 1, NULL, NULL, 0);
        }
    }
    close(watch);
    close(channel);
    cache_abandon();
    kernel_broker_end_members(&role, kill_member, NULL);
    // The instance's processes are all in the broker's host process group (the guest's groups are
    // the process table's).
    while (waitpid(0, NULL, __WALL) > 0 || errno == EINTR) {}
    // Nobody changes the volumes any more. What could not be kept is an error of an instance that had none.
    // One that lost a session was ended for it, whatever its status says.
    char message[CONTROL_MESSAGE_BYTES];
    const CloudfsEnd kept = linux_cloudfs_finish(message, sizeof(message));
    const int failed = kept == CLOUDFS_TAKEN_OVER || (kept && WIFEXITED(status) && !WEXITSTATUS(status));
    linux_instance_control_tell(
        broker.control, &(ControlEnd){.reason = kept == CLOUDFS_TAKEN_OVER ? CONTROL_ENDED_TAKEN_OVER
                                                : kept                     ? CONTROL_ENDED_UNSAVED
                                                : stop_asked               ? CONTROL_ENDED_STOPPED
                                                : WIFEXITED(status)        ? CONTROL_ENDED_EXITED
                                                                           : CONTROL_ENDED_KILLED,
                                      .status = failed ? EXIT_BROKER_FAILURE : kernel_control_shell_status(status),
                                      .message = message});
    if (failed) _exit(EXIT_BROKER_FAILURE);
    if (WIFSIGNALED(status)) {
        int signal = WTERMSIG(status);
        struct rlimit none = {0, 0};
        setrlimit(RLIMIT_CORE, &none); // pid 1 has dumped its core already if it did
        // Nor to a core_pattern that pipes to a program, which RLIMIT_CORE does not stop (as the
        // worker's default_action, host/linux/signals.c).
        prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
        sigset_t one;
        sigemptyset(&one);
        sigaddset(&one, signal);
        struct sigaction action = {.sa_handler = SIG_DFL};
        sigaction(signal, &action, NULL);
        sigprocmask(SIG_UNBLOCK, &one, NULL);
        kill(getpid(), signal);
    }
    _exit(WIFEXITED(status) ? WEXITSTATUS(status) : EXIT_BROKER_FAILURE);
}

// The broker's children: pid 1, and the orphans it adopted as the subreaper. Their ends, stops
// and continues go to the table, as a worker's reaper reports its own children's.
static void reap_children(void) {
    KernelProcessTable *table = &broker.instance.processes;
    for (;;) {
        int status;
        struct rusage usage;
        pid_t pid = linux_reap_child(&broker.instance.instance, &status, &usage);
        if (pid <= 0) return;
        if (WIFSTOPPED(status) || WIFCONTINUED(status)) {
            // A host stop, from outside the instance (the instance's own stops are the kernel's).
            kernel_ptable_stopped(table, kernel_ptable_pid_of_host(table, pid), WIFSTOPPED(status) ? WSTOPSIG(status) : 0);
            continue;
        }
        if (kernel_broker_gone(&role, pid, &status, time_ns(usage.ru_utime), time_ns(usage.ru_stime)))
            end_instance(status);
    }
}

// Pid 1 stopped by the terminal (^Z, or a background read or write), which its worker tells the
// broker (SIGCHLD): the broker stops too, as the host stops a job, so that the caller's shell sees
// its job stop and continues the whole group, pid 1 included. The host drops the SIGTSTP when the
// broker's group is orphaned, as it would the job's own. Once for each stop of pid 1.
static void follow_first(void) {
    if (!kernel_broker_follow(&role)) return;
    (void)signal(SIGTSTP, SIG_DFL);
    linux_signal_self(SIGTSTP); // not raise(): its tkill is not on the broker's filter
    (void)signal(SIGTSTP, SIG_IGN);
}

// When the broker ends the instance itself after a `stop` it handed the first process, should
// that process not have ended by then (CLOCK_MONOTONIC, ns; 0: no stop is under way).
static uint64_t stop_deadline;
static uint64_t stop_latest;  // the deadline is never put off beyond this
static uint64_t stop_written; // what the first process had written of its translations at the last deadline

// How long the first process has to keep what the instance shared and end, after `stop`. A whole
// system's translations are gigabytes, and the first process writes them while the rest of the
// instance still runs (refactor/30-persistent-translations.md, section 14.5): as long as the file
// it writes grows, it is given STOP_PATIENCE_MORE_NS more, up to STOP_PATIENCE_MOST_NS after the
// stop. A process that writes nothing is stuck, and ends at the first deadline as before.
enum {
    STOP_PATIENCE_NS = 10 * 1000 * 1000 * 1000ull,
    STOP_PATIENCE_MORE_NS = 2 * 1000 * 1000 * 1000ull,
    STOP_PATIENCE_MOST_NS = 60 * 1000 * 1000 * 1000ull,
};

// The bytes of the files the first process is writing now (cache_serve, WRITE), 0 when none.
static uint64_t cache_being_written(void) {
    uint64_t bytes = 0;
    int directory = cache.directory[0] ? open(cache.directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC) : -1;
    if (directory < 0) return 0;
    for (unsigned i = 0; i < LINUX_BROKER_CACHE_FILES; ++i) {
        struct stat status;
        if (cache.files[i].temporary[0] && !fstatat(directory, cache.files[i].temporary, &status, AT_SYMLINK_NOFOLLOW))
            bytes += (uint64_t)status.st_size;
    }
    close(directory);
    return bytes;
}

static uint64_t monotonic_now(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000000u + (uint64_t)now.tv_nsec;
}

// As SIGKILL ends pid 1: the broker reaps it and ends the instance with its status.
static void kill_first(void) { kill(broker.first, SIGKILL); }

// The same from another thread than the one that reaps, for which the number may be another process's by now.
static void kill_first_from_thread(void) {
    if (syscall(SYS_pidfd_send_signal, broker.first_pidfd, SIGKILL, NULL, 0) && errno != ESRCH) kill_first();
}

// The command `line` of `client` is whole: it goes to the first process with the connection.
// `stop` too, which keeps what the instance shared, answers and ends pid 1 as SIGKILL does (the
// worker's ControlHost.stop); but the instance must end whatever its first process is doing, so
// the broker ends it itself when it cannot hand the command over or pid 1 is still there at the
// deadline (a frozen or stuck process).
static void carry_out_control(void *context, int client, const char *line) {
    (void)context;
    ControlStream stream = posix_control_stream(&client);
    if (linux_cloudfs_control(&stream, line)) { // this process's own business
        close(client);
        return;
    }
    int stop = kernel_control_is_stop(line);
    stop_asked |= stop;
    int error = posix_control_hand(control_pair, client, line);
    if (stop && error) {
        kernel_control_answer(&stream, 0, "");
        kill_first();
    } else if (stop) {
        if (!stop_deadline) {
            stop_deadline = monotonic_now() + STOP_PATIENCE_NS;
            stop_latest = stop_deadline - STOP_PATIENCE_NS + STOP_PATIENCE_MOST_NS;
            stop_written = 0;
        }
    } else if (error) {
        kernel_control_answer(&stream, error,
                              error == -LINUX_EAGAIN ? "the instance is busy with earlier commands"
                                                     : "the instance's first process takes no commands");
    }
    close(client);
}

// The poll's timeout: until the stop's deadline, if one is set; at it, pid 1 ends.
static int stop_wait_ms(void) {
    if (!stop_deadline) return -1;
    uint64_t now = monotonic_now();
    if (now >= stop_deadline && now < stop_latest) {
        // Still writing what it keeps: not stuck.
        uint64_t written = cache_being_written();
        if (written > stop_written) {
            stop_written = written;
            stop_deadline = now + STOP_PATIENCE_MORE_NS < stop_latest ? now + STOP_PATIENCE_MORE_NS : stop_latest;
        }
    }
    if (now >= stop_deadline) {
        kill_first();
        stop_deadline = 0; // the reap ends the instance
        return -1;
    }
    return (int)((stop_deadline - now + 999999) / 1000000);
}

static int watch_realtime(void) {
    int fd = timerfd_create(CLOCK_REALTIME, TFD_CLOEXEC | TFD_NONBLOCK);
    if (fd < 0) return -1;
    // A disarmed timer still listens for clock changes and has no normal expirations.
    const struct itimerspec disarmed = {0};
    if (!timerfd_settime(fd, TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET, &disarmed, NULL)) return fd;
    close(fd);
    return -1;
}

// The realtime clock's timer is ready: when the clock was set, the instance's timers hear of it.
static void realtime_ready(int realtime) {
    uint64_t unused;
    if (read(realtime, &unused, sizeof(unused)) < 0 && errno == ECANCELED)
        kernel_timerfd_realtime_changed(role.instance);
}

static _Noreturn void serve(int realtime) {
    // The terminal's signals reach the whole foreground group, pid 1 included, which decides;
    // SIGTERM and SIGHUP sent to the broker are sent to the instance's first process.
    const int ignored[] = {SIGINT, SIGQUIT, SIGTSTP, SIGTTIN, SIGTTOU, SIGWINCH, SIGPIPE};
    for (size_t index = 0; index < sizeof(ignored) / sizeof(ignored[0]); ++index) (void)signal(ignored[index], SIG_IGN);
    sigset_t handled;
    sigemptyset(&handled);
    sigaddset(&handled, SIGCHLD);
    sigaddset(&handled, SIGTERM);
    sigaddset(&handled, SIGHUP);
    sigprocmask(SIG_BLOCK, &handled, NULL);
    int signals = signalfd(-1, &handled, SFD_CLOEXEC | SFD_NONBLOCK);
    if (signals < 0) fail("cannot take signals");
    reap_children(); // pid 1 may have ended already
    enum { FIXED = 3 + LINUX_CONTROL_POLLS };
    static struct pollfd pollers[FIXED + KERNEL_DIALS];
    static KernelDialerWait dials[KERNEL_DIALS];
    for (;;) {
        pollers[0] = (struct pollfd){.fd = channel, .events = POLLIN};
        pollers[1] = (struct pollfd){.fd = signals, .events = POLLIN};
        pollers[2] = (struct pollfd){.fd = realtime, .events = POLLIN};
        linux_instance_control_polls(broker.control, pollers + 3); // the broker never waits for a client
        size_t count = kernel_broker_dial_waits(&role, dials, KERNEL_DIALS);
        for (size_t i = 0; i < count; ++i)
            pollers[FIXED + i] = (struct pollfd){
                .fd = (int)dials[i].socket, .events = dials[i].events & KERNEL_DIAL_WAIT_OUT ? POLLOUT : POLLIN};
        if (poll(pollers, FIXED + count, stop_wait_ms()) < 0) {
            if (errno == EINTR) continue;
            fail("cannot wait");
        }
        for (size_t i = 0; i < count; ++i)
            if (pollers[FIXED + i].revents) kernel_broker_dial_step(&role, dials[i].socket);
        if (pollers[2].revents & POLLIN) realtime_ready(realtime);
        if (pollers[0].revents & POLLIN) serve_request();
        linux_instance_control_serve(broker.control, pollers + 3, carry_out_control, NULL);
        if (pollers[1].revents & POLLIN) {
            struct signalfd_siginfo info;
            while (read(signals, &info, sizeof(info)) == (ssize_t)sizeof(info))
                if (info.ssi_signo != SIGCHLD) kill(broker.first, (int)info.ssi_signo);
            reap_children();
            follow_first();
        }
    }
}

// Every held descriptor is open in the broker's process: as many as the host lets it have.
static void raise_file_limit(void) {
    struct rlimit files;
    if (!getrlimit(RLIMIT_NOFILE, &files) && files.rlim_cur < files.rlim_max) {
        files.rlim_cur = files.rlim_max;
        setrlimit(RLIMIT_NOFILE, &files);
    }
}

void linux_broker_start(KernelInstanceShared *shared, const KernelProcessTableHost *table_host, char *egress,
                        LinuxInstanceControl *control) {
    const int named = control->name.listener >= 0;
    int ends[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, ends)) fail("cannot make the channel");
    int handed[2] = {-1, -1};
    if (named && socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, handed)) fail("cannot make the control channel");
    broker.control = control;
    int watched[2];
    if (pipe2(watched, O_CLOEXEC)) fail("cannot make the watch");
    int on = 1;
    if (setsockopt(ends[0], SOL_SOCKET, SO_PASSCRED, &on, sizeof(on))) fail("cannot make the channel");
    if (kernel_local_instance_init(&broker.instance, shared, 1, table_host, kernel_wake_host(), NULL)) {
        errno = EINVAL;
        fail("cannot make the process table");
    }
    kernel_darwin_instance_add(&broker.instance);
    broker.instance.processes.lock_host = getpid();
    broker.instance.instance.release_handle = release_own;
    broker.instance.instance.reap_sockets = reap_sockets;
    kernel_broker_init(&role, &broker.instance.instance, &broker_host, NULL, close_socket, getpid());
    // The proxy is the broker's own: it reads the egress setting before any member does, and a
    // member never names the proxy or its credentials (`egress`, as the worker reads it).
    const KernelDialerHost dial_host = posix_dialer_host(NULL);
    kernel_broker_set_egress(&role, egress, &dial_host);
    broker.deny_net = egress && strcmp(egress, "deny") == 0;
    raise_file_limit();
    // The broker creates files, directories and FIFOs for every member, with the mode core made
    // from the guest's umask: the host's own (the caller's, 022 as a rule) must not mask it again.
    // Set before the first fork, so that the first process starts with it too, as a worker does.
    umask(0);
    // Host orphans of the instance come to the broker, which keeps them its descendants.
    if (prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0)) fail("cannot be the subreaper");
    // Once for the instance: every process of it is forked from here and inherits the filter.
    if (linux_syscall_filter_install())
        fail("cannot install the system call filter (--debug no-seccomp runs without it)");
    int realtime = watch_realtime();
    if (realtime >= 0) kernel_timerfd_monitor_realtime(&broker.instance.instance);
    void *shm = mmap(NULL, sizeof(BioShm), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    broker.shm = shm == MAP_FAILED ? NULL : shm;
    for (unsigned i = 0; i < BIO_DIR_TABLE_CAP; ++i) atomic_store_explicit(&broker.dir_fds[i], -1, memory_order_relaxed);
    fflush(NULL);
    pid_t first = fork();
    if (first < 0) {
        linux_spawn_limit_report(errno);
        fail("cannot start the first process");
    }
    if (!first) {
        close(ends[0]);
        close(watched[1]);
        if (realtime >= 0) close(realtime);
        channel = ends[1];
        watch = watched[0];
        // The name is the broker's to answer at; this process takes what the broker hands it.
        linux_instance_control_forget(control);
        if (named) {
            close(handed[0]);
            control_pair = handed[1];
        }
        linux_broker_watch();
        return;
    }
    if (named) {
        close(handed[1]);
        control_pair = handed[0];
    }
    close(ends[1]);
    close(watched[0]);
    channel = ends[0];
    watch = watched[1];
    broker.first = first;
    role.first = first;
    // From here this process only serves and reaps: it waits for no word a member asks under.
    broker.instance.processes.broker = 1;
    start_shm_thread();
    broker.first_pidfd = broker_pidfd_open(first);
    linux_cloudfs_start(&broker.instance.processes, kill_first_from_thread);
    // The setting is read: its text, which may hold credentials, leaves this process's memory
    // (and its command line, where the text is).
    if (egress) memset(egress, 0, strlen(egress));
    serve(realtime);
}

// ---- The in-process transport -------------------------------------------------------------------
//
// Every guest process of the instance runs in this host process: the broker is a thread of it.
// A member's descriptor is already the broker's, so moving one is a dup; the members call the role
// directly (kernel_broker_inprocess_install). The thread steps the dials, hears of the realtime
// clock's changes, and follows pid 1's terminal stops.

// The thread's wake: an eventfd that a dial's start and pid 1's stops and continues write.
static int inprocess_wake = -1;
// How the host process stops as a job (linux_signals_stop_host).
static void (*stop_host)(void);

static int same_process(void *context, int64_t process) {
    (void)context;
    return process == getpid() ? 0 : -LINUX_ESRCH;
}

static int duplicate(int64_t handle, int64_t *out) {
    if (handle < 0 || handle > INT32_MAX) return -LINUX_EBADF;
    int fd = fcntl((int)handle, F_DUPFD_CLOEXEC, 0);
    if (fd < 0) return errno == EBADF ? -LINUX_EBADF : errno == EMFILE ? -LINUX_ENOBUFS : linux_error(errno);
    *out = fd;
    return 0;
}

static int inprocess_import(void *context, int64_t requester, int64_t source, int64_t handle, int64_t *out,
                            uint32_t *flags) {
    (void)context, (void)requester, (void)source, (void)flags;
    return duplicate(handle, out);
}

static int inprocess_take(void *context, int64_t requester, int64_t handle, int64_t received, int64_t *own) {
    (void)context, (void)requester, (void)received;
    return duplicate(handle, own);
}

static int inprocess_give(void *context, int64_t requester, int64_t own, int64_t *out) {
    (void)context, (void)requester;
    return duplicate(own, out);
}

static const KernelBrokerHost inprocess_host = {
    .member = same_process, .import = inprocess_import, .take = inprocess_take, .give = inprocess_give, .drop = drop};

static void wake_inprocess(KernelBroker *woken) {
    (void)woken;
    uint64_t one = 1;
    if (inprocess_wake >= 0 && write(inprocess_wake, &one, sizeof(one)) < 0) {} // a full counter wakes as well
}

void linux_broker_first_stopped(void) {
    if (inprocess_wake >= 0) wake_inprocess(&role);
    else kill(getppid(), SIGCHLD);
}

static void *serve_inprocess(void *argument) {
    int realtime = (int)(intptr_t)argument;
    enum { FIXED = 2 };
    static struct pollfd pollers[FIXED + KERNEL_DIALS];
    static KernelDialerWait dials[KERNEL_DIALS];
    for (;;) {
        pollers[0] = (struct pollfd){.fd = inprocess_wake, .events = POLLIN};
        pollers[1] = (struct pollfd){.fd = realtime, .events = POLLIN};
        size_t count = kernel_broker_dial_waits(&role, dials, KERNEL_DIALS);
        for (size_t i = 0; i < count; ++i)
            pollers[FIXED + i] = (struct pollfd){
                .fd = (int)dials[i].socket, .events = dials[i].events & KERNEL_DIAL_WAIT_OUT ? POLLOUT : POLLIN};
        if (poll(pollers, FIXED + count, -1) < 0) continue;
        for (size_t i = 0; i < count; ++i)
            if (pollers[FIXED + i].revents) kernel_broker_dial_step(&role, dials[i].socket);
        if (pollers[1].revents & POLLIN) realtime_ready(realtime);
        if (pollers[0].revents & POLLIN) {
            uint64_t woken;
            if (read(inprocess_wake, &woken, sizeof(woken)) < 0) {}
            // The caller's shell waits for this host process: it stops with pid 1's terminal stop.
            if (kernel_broker_follow(&role)) stop_host();
        }
    }
    return NULL;
}

void linux_broker_start_inprocess(Instance *instance, const char *egress, void (*stop)(void)) {
    stop_host = stop;
    kernel_broker_init(&role, instance, &inprocess_host, NULL, close_socket, getpid());
    role.first = getpid();
    role.wake = wake_inprocess;
    const KernelDialerHost dial_host = posix_dialer_host(NULL);
    kernel_broker_set_egress(&role, egress, &dial_host);
    broker.deny_net = egress && strcmp(egress, "deny") == 0;
    kernel_broker_inprocess_install(&role, instance);
    raise_file_limit();
    // As the broker process does once for the instance, before any guest thread.
    if (linux_syscall_filter_install())
        fail("cannot install the system call filter (--debug no-seccomp runs without it)");
    inprocess_wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (inprocess_wake < 0) fail("cannot make the broker's wake");
    int realtime = watch_realtime();
    if (realtime >= 0) kernel_timerfd_monitor_realtime(instance);
    // The thread takes no signal: the guest's go to its own threads.
    sigset_t all, previous;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &previous);
    pthread_attr_t attributes;
    pthread_t thread;
    int error = pthread_attr_init(&attributes);
    if (!error) {
        pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
        pthread_attr_setstacksize(&attributes, 256 << 10);
        error = pthread_create(&thread, &attributes, serve_inprocess, (void *)(intptr_t)realtime);
        pthread_attr_destroy(&attributes);
    }
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    if (error) {
        linux_spawn_limit_report(error);
        errno = error;
        fail("cannot start the broker's thread");
    }
}

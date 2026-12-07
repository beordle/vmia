// The Linux worker's instance broker (broker.h): the broker process, and a member's side of it.

#include "broker.h"
#include "host_process.h"
#include "syscall_filter.h"
#include "core/instance/broker.h"
#include "core/instance/broker_role.h"
#include "../../core/errno_map.h"
#include "../posix/ipc.h"
#include "../posix/dialer_host.h"
#include "core/net/dialer.h"
#include "core/net/socket_state.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/eventfd.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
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
    kill(getpid(), SIGKILL);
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
        errno = error;
        fail("cannot watch the broker");
    }
}

// The host kernel itself ends the member: the watch's read end signals its owner when the last
// write end closes (O_ASYNC), and the signal it sends is SIGKILL (F_SETSIG). The owner belongs to
// the open file description, which a fork child shares with its parent, so each member opens one
// of its own, through /proc. No thread waits, so a fork child has nothing to start again.
void linux_broker_watch(void) {
    if (watch < 0) return; // the in-process broker: nothing outlives this host process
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
    if (poll(&broker, 1, 0) > 0) kill(getpid(), SIGKILL);
}

// One request with at most one descriptor each way: 0, or a negative Linux errno.
static int call(unsigned operation, int64_t handle, uint64_t reserved, int send_fd, int64_t *value, int *file) {
    KernelBrokerRequest request = kernel_broker_request(operation, getpid(), handle);
    request.reserved = reserved;
    KernelBrokerReply reply;
    *file = -1;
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

static struct {
    KernelLocalInstance instance; // the shared memory, which the broker reports deaths into
    pid_t first;                  // guest pid 1's host process
    LinuxControlName control;     // the instance's name, which the broker answers at
} broker;

// A member is a descendant: the broker is every member's nearest subreaper, so a member's parent
// only ever moves closer to it, and nothing outside its tree enters it.
static int member(void *context, int64_t process) {
    (void)context;
    pid_t self = getpid();
    pid_t pid = (pid_t)process;
    if (process <= 0 || process != pid || pid == self) return -LINUX_ESRCH;
    for (unsigned depth = 0; depth < ANCESTRY_LIMIT; ++depth) {
        pid = linux_host_parent(pid);
        if (pid == self) return 0;
        if (pid <= 1) return -LINUX_ESRCH;
    }
    return -LINUX_ESRCH;
}

static int alive(int pidfd) { return !syscall(SYS_pidfd_send_signal, pidfd, 0, NULL, 0); }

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
    int pidfd = (int)syscall(SYS_pidfd_open, (pid_t)source, 0);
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

// One request from the channel: answered on the reply socket that came with it.
static void serve_request(void) {
    unsigned char message[sizeof(KernelBrokerRequest) + sizeof(KernelDialRequest)];
    int fds[2];
    size_t count;
    int64_t sender;
    ssize_t size = ipc_receive_from(channel, message, sizeof(message), fds, 2, &count, MSG_DONTWAIT, &sender);
    if (size < 0 || !count) return;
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
    if (count > 1) close(fds[1]);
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
    int pidfd = (int)syscall(SYS_pidfd_open, (pid_t)host, 0);
    if (pidfd < 0) return;
    if (!member(NULL, host)) syscall(SYS_pidfd_send_signal, pidfd, SIGKILL, NULL, 0);
    close(pidfd);
}

// The instance ends with its first process: every member goes, by its watch first (the watch's
// write end closes), then a kill for each one the table knows, in case one cannot run its watch.
static _Noreturn void end_instance(int status) {
    // Nothing answers at the name from here on.
    linux_control_release(&broker.control);
    close(watch);
    close(channel);
    kernel_broker_end_members(&role, kill_member, NULL);
    // The instance's processes are all in the broker's host process group (the guest's groups are
    // the process table's).
    while (waitpid(0, NULL, __WALL) > 0 || errno == EINTR) {}
    if (WIFSIGNALED(status)) {
        int signal = WTERMSIG(status);
        struct rlimit none = {0, 0};
        setrlimit(RLIMIT_CORE, &none); // pid 1 has dumped its core already if it did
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
        if (kernel_broker_gone(&role, pid, status, time_ns(usage.ru_utime), time_ns(usage.ru_stime)))
            end_instance(status);
    }
}

// Pid 1 stopped by the terminal (^Z, or a background read or write), which its worker tells the
// broker (SIGCHLD): the broker stops too, as the host stops a job, so that the caller's shell sees
// its job stop and continues the whole group, pid 1 included. The host drops the SIGTSTP when the
// broker's group is orphaned, as it would the job's own. Once for each stop of pid 1.
static void follow_first(void) {
    if (!kernel_broker_follow(&role)) return;
    signal(SIGTSTP, SIG_DFL);
    raise(SIGTSTP);
    signal(SIGTSTP, SIG_IGN);
}

// The clients of the control channel (core/instance/control.h) that have not said what they want
// yet. The broker never waits for one: it takes what a client has sent as it comes, among the
// instance's other business, and a client that says nothing only holds its place here until
// another needs it.
enum { CONTROL_CLIENTS = 8 };
static struct {
    int fd; // -1: free
    uint64_t order;
    size_t used;
    char line[CONTROL_LINE_BYTES];
} control_clients[CONTROL_CLIENTS];

static void accept_control(void) {
    static uint64_t order;
    int client = accept4(broker.control.listener, NULL, NULL, SOCK_CLOEXEC);
    if (client < 0) return;
    size_t slot = 0;
    for (size_t i = 0; i < CONTROL_CLIENTS; ++i) {
        if (control_clients[i].fd < 0) {
            slot = i;
            break;
        }
        if (control_clients[i].order < control_clients[slot].order) slot = i;
    }
    if (control_clients[slot].fd >= 0) close(control_clients[slot].fd); // the one that has waited longest
    control_clients[slot].fd = client;
    control_clients[slot].order = ++order;
    control_clients[slot].used = 0;
}

// The command of the client in `slot` is whole: `stop` the broker carries out itself, as the
// instance must end whatever its first process is doing; any other goes to the first process with
// the connection.
static void carry_out_control(size_t slot) {
    int client = control_clients[slot].fd;
    const char *line = control_clients[slot].line;
    ControlStream stream = linux_control_stream(&client);
    if (kernel_control_is_stop(line)) {
        kernel_control_answer(&stream, 0, "");
        // As SIGKILL ends pid 1: the broker reaps it and ends the instance with its status.
        kill(broker.first, SIGKILL);
    } else {
        int error = linux_control_hand(control_pair, client, line);
        if (error)
            kernel_control_answer(&stream, error,
                                  error == -LINUX_EAGAIN ? "the instance is busy with earlier commands"
                                                         : "the instance's first process takes no commands");
    }
    close(client);
    control_clients[slot].fd = -1;
}

// Takes what the client in `slot` has sent, up to the end of its command line and no further: what
// follows a snapshot's reply is the first process's to read.
static void read_control(size_t slot) {
    int client = control_clients[slot].fd;
    char *line = control_clients[slot].line;
    size_t used = control_clients[slot].used;
    ssize_t seen = recv(client, line + used, CONTROL_LINE_BYTES - used, MSG_PEEK | MSG_DONTWAIT);
    if (seen < 0 && (errno == EAGAIN || errno == EINTR)) return;
    char *end = seen > 0 ? memchr(line + used, '\n', (size_t)seen) : NULL;
    size_t take = end ? (size_t)(end - (line + used)) + 1 : seen > 0 ? (size_t)seen : 0;
    if (!take || recv(client, line + used, take, MSG_DONTWAIT) != (ssize_t)take ||
        (!end && used + take == CONTROL_LINE_BYTES)) {
        // Gone, or what it sends is no command line.
        close(client);
        control_clients[slot].fd = -1;
        return;
    }
    control_clients[slot].used = used + take;
    if (!end) return;
    *end = 0;
    carry_out_control(slot);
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
    for (size_t index = 0; index < sizeof(ignored) / sizeof(ignored[0]); ++index) signal(ignored[index], SIG_IGN);
    sigset_t handled;
    sigemptyset(&handled);
    sigaddset(&handled, SIGCHLD);
    sigaddset(&handled, SIGTERM);
    sigaddset(&handled, SIGHUP);
    sigprocmask(SIG_BLOCK, &handled, NULL);
    int signals = signalfd(-1, &handled, SFD_CLOEXEC | SFD_NONBLOCK);
    if (signals < 0) fail("cannot take signals");
    reap_children(); // pid 1 may have ended already
    enum { FIXED = 4 + CONTROL_CLIENTS };
    static struct pollfd pollers[FIXED + KERNEL_DIALS];
    for (size_t i = 0; i < CONTROL_CLIENTS; ++i) control_clients[i].fd = -1;
    static KernelDialerWait dials[KERNEL_DIALS];
    for (;;) {
        pollers[0] = (struct pollfd){.fd = channel, .events = POLLIN};
        pollers[1] = (struct pollfd){.fd = signals, .events = POLLIN};
        pollers[2] = (struct pollfd){.fd = realtime, .events = POLLIN};
        pollers[3] = (struct pollfd){.fd = broker.control.listener, .events = POLLIN}; // -1: none
        for (size_t i = 0; i < CONTROL_CLIENTS; ++i)
            pollers[4 + i] = (struct pollfd){.fd = control_clients[i].fd, .events = POLLIN};
        size_t count = kernel_broker_dial_waits(&role, dials, KERNEL_DIALS);
        for (size_t i = 0; i < count; ++i)
            pollers[FIXED + i] = (struct pollfd){
                .fd = (int)dials[i].socket, .events = dials[i].events & KERNEL_DIAL_WAIT_OUT ? POLLOUT : POLLIN};
        if (poll(pollers, FIXED + count, -1) < 0) {
            if (errno == EINTR) continue;
            fail("cannot wait");
        }
        for (size_t i = 0; i < count; ++i)
            if (pollers[FIXED + i].revents) kernel_broker_dial_step(&role, dials[i].socket);
        if (pollers[2].revents & POLLIN) realtime_ready(realtime);
        if (pollers[0].revents & POLLIN) serve_request();
        for (size_t i = 0; i < CONTROL_CLIENTS; ++i)
            if (pollers[4 + i].revents) read_control(i);
        if (pollers[3].revents & POLLIN) accept_control();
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
                        LinuxControlName *control) {
    int ends[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, ends)) fail("cannot make the channel");
    int handed[2] = {-1, -1};
    if (control && socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, handed)) fail("cannot make the control channel");
    broker.control = control ? *control : (LinuxControlName){.listener = -1, .directory = -1};
    int watched[2];
    if (pipe2(watched, O_CLOEXEC)) fail("cannot make the watch");
    int on = 1;
    if (setsockopt(ends[0], SOL_SOCKET, SO_PASSCRED, &on, sizeof(on))) fail("cannot make the channel");
    if (kernel_local_instance_init(&broker.instance, shared, 1, table_host, kernel_wake_host(), NULL)) {
        errno = EINVAL;
        fail("cannot make the process table");
    }
    broker.instance.processes.lock_host = getpid();
    broker.instance.instance.release_handle = release_own;
    broker.instance.instance.reap_sockets = reap_sockets;
    kernel_broker_init(&role, &broker.instance.instance, &broker_host, NULL, close_socket, getpid());
    // The proxy is the broker's own: it reads the egress setting before any member does, and a
    // member never names the proxy or its credentials (`egress`, as the worker reads it).
    const KernelDialerHost dial_host = posix_dialer_host(NULL);
    kernel_broker_set_egress(&role, egress, &dial_host);
    raise_file_limit();
    // Host orphans of the instance come to the broker, which keeps them its descendants.
    if (prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0)) fail("cannot be the subreaper");
    // Once for the instance: every process of it is forked from here and inherits the filter.
    if (linux_syscall_filter_install())
        fail("cannot install the system call filter (--debug no-seccomp runs without it)");
    int realtime = watch_realtime();
    if (realtime >= 0) kernel_timerfd_monitor_realtime(&broker.instance.instance);
    fflush(NULL);
    pid_t first = fork();
    if (first < 0) fail("cannot start the first process");
    if (!first) {
        close(ends[0]);
        close(watched[1]);
        if (realtime >= 0) close(realtime);
        channel = ends[1];
        watch = watched[0];
        // The name is the broker's to answer at; this process takes what the broker hands it.
        if (control) {
            linux_control_forget(control);
            close(handed[0]);
            control_pair = handed[1];
        }
        linux_broker_watch();
        return;
    }
    if (control) {
        close(handed[1]);
        control_pair = handed[0];
    }
    close(ends[1]);
    close(watched[0]);
    channel = ends[0];
    watch = watched[1];
    broker.first = first;
    role.first = first;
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
        errno = error;
        fail("cannot start the broker's thread");
    }
}

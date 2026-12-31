// The Linux worker's zygote (host/linux/zygote.h).

#include "zygote.h"
#include "broker.h"
#include "spawn_limit.h"
#include "host/posix/control.h"
#include "../posix/ipc.h"
#include "host/posix/errno_map.h"
#include "../../core/instance/instance.h"

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

enum { EXIT_ZYGOTE_FAILURE = 125 };

typedef struct {
    int32_t pid;
    uint32_t spawn; // a vmia exec request, whose last handle is the client's connection
    uint32_t handle_count;
    uint64_t size; // the record's, which follows on the reply socket
} Request;

// The clients of the processes it started for vmia exec, by guest pid, until each ends.
typedef struct Client {
    struct Client *next;
    int32_t pid;
    int fd;
} Client;
static struct {
    pthread_mutex_t lock;
    Client *first;
} clients = {.lock = PTHREAD_MUTEX_INITIALIZER};

// The zygote's end, which only it reads, and the end every worker sends on.
static int zygote_end = -1, worker_end = -1;

static _Noreturn void fail(const char *message) {
    fprintf(stderr, "vmia: zygote: %s: %s\n", message, strerror(errno));
    _exit(EXIT_ZYGOTE_FAILURE);
}

// The whole of `size` bytes, through interruptions. 0, or -1 with errno.
static int write_all(int fd, const void *data, size_t size) {
    for (size_t done = 0; done < size;) {
        ssize_t wrote = write(fd, (const char *)data + done, size - done);
        if (wrote < 0 && errno == EINTR) continue;
        if (wrote <= 0) return -1;
        done += (size_t)wrote;
    }
    return 0;
}

static int read_all(int fd, void *data, size_t size) {
    for (size_t done = 0; done < size;) {
        ssize_t got = read(fd, (char *)data + done, size - done);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) {
            if (!got) errno = EPIPE;
            return -1;
        }
        done += (size_t)got;
    }
    return 0;
}

// Sends a request with `handles` and `data`, and takes the answer: the new worker's host pid, or a
// negative errno.
static int64_t ask(int32_t pid, int spawn, const int *handles, size_t count, const void *data, size_t size) {
    if (count + 1 > IPC_FD_LIMIT) return -LINUX_EINVAL;
    int reply[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, reply)) return -linux_errno_from_posix(errno);
    int fds[IPC_FD_LIMIT] = {reply[1]};
    for (size_t index = 0; index < count; ++index) fds[index + 1] = handles[index];
    Request request = {.pid = pid, .spawn = (uint32_t)spawn, .handle_count = (uint32_t)count, .size = size};
    int64_t result = -LINUX_EIO;
    int sent = ipc_send(worker_end, &request, sizeof(request), fds, count + 1, 0);
    close(reply[1]);
    if (!sent && !write_all(reply[0], data, size) && !read_all(reply[0], &result, sizeof(result))) {
        close(reply[0]);
        return result;
    }
    result = -linux_errno_from_posix(errno);
    close(reply[0]);
    return result;
}

int64_t linux_zygote_exec(struct KernelTask *task, int32_t pid, const KernelHandoff *record,
                          struct KernelExecStart *start) {
    (void)task, (void)start; // it answers at once
    int fds[IPC_FD_LIMIT];
    if (record->handle_count >= IPC_FD_LIMIT) return -LINUX_EINVAL;
    for (size_t index = 0; index < record->handle_count; ++index) fds[index] = (int)record->handles[index];
    return ask(pid, 0, fds, record->handle_count, record->data, record->size);
}

int64_t linux_zygote_spawn(int32_t pid, const void *request, size_t size, const int streams[3], int client) {
    const int fds[4] = {streams[0], streams[1], streams[2], client};
    return ask(pid, 1, fds, 4, request, size);
}

// LinuxProcessHost.ended in the zygote: a process it started for vmia exec ended, and its client
// hears of it. The table still knows the host pid here (it hears of the end next).
static void ended(Instance *instance, pid_t host, int status) {
    int32_t pid = kernel_ptable_pid_of_host(instance->processes, host);
    Client *found = NULL;
    pthread_mutex_lock(&clients.lock);
    for (Client **link = &clients.first; *link; link = &(*link)->next)
        if ((*link)->pid == pid) {
            found = *link;
            *link = found->next;
            break;
        }
    pthread_mutex_unlock(&clients.lock);
    if (!found) return;
    ControlStream stream = posix_control_stream(&found->fd);
    // A process that ended with the instance is the instance's end, which the client reads as the
    // connection's close (kernel_instance_ending); a client that went away is no matter.
    if (!kernel_instance_ending(instance)) kernel_control_exited(&stream, status);
    close(found->fd);
    free(found);
}

// Keeps `fd`, the client of guest process `pid` that is about to start. 0, or -1 without memory.
static int keep_client(int32_t pid, int fd) {
    Client *client = malloc(sizeof(*client));
    if (!client) return -1;
    pthread_mutex_lock(&clients.lock);
    *client = (Client){clients.first, pid, fd};
    clients.first = client;
    pthread_mutex_unlock(&clients.lock);
    return 0;
}

// Lets go of the client of `pid`, whose process never started, and closes it.
static void forget_client(int32_t pid) {
    pthread_mutex_lock(&clients.lock);
    for (Client **link = &clients.first; *link; link = &(*link)->next)
        if ((*link)->pid == pid) {
            Client *client = *link;
            *link = client->next;
            close(client->fd);
            free(client);
            break;
        }
    pthread_mutex_unlock(&clients.lock);
}

// In a worker the zygote forked: the clients are the zygote's.
static void drop_clients(void) {
    for (Client *client = clients.first, *next; client; client = next) {
        next = client->next;
        close(client->fd);
        free(client);
    }
    clients.first = NULL;
    pthread_mutex_init(&clients.lock, NULL);
}

// The zygote: one request at a time. Returns in each child it forks, with its start.
static const LinuxZygoteStart *serve(LinuxProcessHost *process_host, pid_t (*fork_child)(void *context, int32_t pid),
                                     void *context) {
    static LinuxZygoteStart start;
    for (;;) {
        Request request;
        int fds[IPC_FD_LIMIT];
        size_t count;
        ssize_t got = ipc_receive(zygote_end, &request, sizeof(request), fds, IPC_FD_LIMIT, &count, 0);
        if (got < 0 && errno == EINTR) continue;
        if (got < 0) fail("cannot read a request");
        if (!count) continue;
        int64_t result = 0;
        void *record = NULL;
        int whole = (size_t)got == sizeof(request) && count == (size_t)request.handle_count + 1 &&
                    (!request.spawn || request.handle_count == 4);
        // A spawn's last handle is its client's connection: out of fds, and the zygote's from here
        // (kept: in `clients`, which a child it forks lets go of; else closed below).
        int client = whole && request.spawn ? fds[--count] : -1, kept = 0;
        if (!whole) result = -LINUX_EINVAL;
        else if (!(record = malloc(request.size ? request.size : 1))) result = -LINUX_ENOMEM;
        else if (read_all(fds[0], record, request.size)) result = -linux_errno_from_posix(errno);
        else if (client >= 0 && !(kept = !keep_client(request.pid, client))) result = -LINUX_ENOMEM;
        pid_t child = result ? -1 : fork_child(context, request.pid);
        if (!child) {
            close(zygote_end);
            close(fds[0]);
            drop_clients();
            process_host->ended = NULL;
            start = (LinuxZygoteStart){.pid = request.pid, .spawn = request.spawn != 0, .record = record,
                                       .size = request.size, .handle_count = count - 1};
            for (size_t index = 1; index < count; ++index) start.handles[index - 1] = fds[index];
            return &start;
        }
        if (!result) result = child > 0 ? child : -linux_errno_from_posix(errno);
        if (kept && child < 0) forget_client(request.pid);
        else if (!kept && client >= 0) close(client);
        write_all(fds[0], &result, sizeof(result)); // a requester that went away is no matter
        for (size_t index = 0; index < count; ++index) close(fds[index]);
        free(record);
    }
}

const LinuxZygoteStart *linux_zygote_start(KernelProcessTable *processes, LinuxProcessHost *process_host,
                                           pid_t (*fork_child)(void *context, int32_t pid), void *context) {
    int ends[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, ends)) fail("cannot make its socket");
    zygote_end = ends[0];
    worker_end = ends[1];
    sigset_t all, previous;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &previous);
    fflush(NULL);
    pid_t zygote = fork();
    if (zygote < 0) {
        linux_spawn_limit_report(errno);
        fail("cannot start");
    }
    if (zygote) {
        close(zygote_end);
        zygote_end = -1;
        pthread_sigmask(SIG_SETMASK, &previous, NULL);
        return NULL;
    }
    processes->lock_host = getpid();
    linux_broker_watch(); // the watch it inherited names its parent
    process_host->ended = ended;
    const LinuxZygoteStart *start = serve(process_host, fork_child, context);
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    return start;
}

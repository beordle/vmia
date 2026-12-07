// The Linux worker's zygote (host/linux/zygote.h).

#include "zygote.h"
#include "broker.h"
#include "../posix/ipc.h"
#include "../../core/errno_map.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

enum { EXIT_ZYGOTE_FAILURE = 125 };

typedef struct {
    int32_t pid;
    uint32_t handle_count;
    uint64_t size; // the record's, which follows on the reply socket
} Request;

// The zygote's end, which only it reads, and the end every worker sends on.
static int zygote_end = -1, worker_end = -1;

static _Noreturn void fail(const char *message) {
    fprintf(stderr, "elfrun-linux: zygote: %s: %s\n", message, strerror(errno));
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

int64_t linux_zygote_exec(struct KernelTask *task, int32_t pid, const KernelHandoff *record) {
    (void)task;
    int reply[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, reply)) return -linux_errno_from_posix(errno);
    int fds[IPC_FD_LIMIT] = {reply[1]};
    for (size_t index = 0; index < record->handle_count; ++index) fds[index + 1] = (int)record->handles[index];
    Request request = {.pid = pid, .handle_count = (uint32_t)record->handle_count, .size = record->size};
    int64_t result = -LINUX_EIO;
    int sent = ipc_send(worker_end, &request, sizeof(request), fds, record->handle_count + 1, 0);
    close(reply[1]);
    if (!sent && !write_all(reply[0], record->data, record->size) && !read_all(reply[0], &result, sizeof(result))) {
        close(reply[0]);
        return result;
    }
    result = -linux_errno_from_posix(errno);
    close(reply[0]);
    return result;
}

// The zygote: one request at a time. Returns in each child it forks, with its start.
static const LinuxZygoteStart *serve(pid_t (*fork_child)(void *context, int32_t pid), void *context) {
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
        if ((size_t)got != sizeof(request) || count != (size_t)request.handle_count + 1) result = -LINUX_EINVAL;
        else if (!(record = malloc(request.size ? request.size : 1))) result = -LINUX_ENOMEM;
        else if (read_all(fds[0], record, request.size)) result = -linux_errno_from_posix(errno);
        pid_t child = result ? -1 : fork_child(context, request.pid);
        if (!child) {
            close(zygote_end);
            close(fds[0]);
            start = (LinuxZygoteStart){.pid = request.pid, .record = record, .size = request.size,
                                       .handle_count = count - 1};
            for (size_t index = 1; index < count; ++index) start.handles[index - 1] = fds[index];
            return &start;
        }
        if (!result) result = child > 0 ? child : -linux_errno_from_posix(errno);
        write_all(fds[0], &result, sizeof(result)); // a requester that went away is no matter
        for (size_t index = 0; index < count; ++index) close(fds[index]);
        free(record);
    }
}

const LinuxZygoteStart *linux_zygote_start(KernelProcessTable *processes,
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
    if (zygote < 0) fail("cannot start");
    if (zygote) {
        close(zygote_end);
        zygote_end = -1;
        pthread_sigmask(SIG_SETMASK, &previous, NULL);
        return NULL;
    }
    processes->lock_host = getpid();
    linux_broker_watch(); // the watch it inherited names its parent
    const LinuxZygoteStart *start = serve(fork_child, context);
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    return start;
}

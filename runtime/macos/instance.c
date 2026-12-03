#include "instance.h"
#include "ipc.h"
#include "instance_jobs.h"
#include "local_namespace.h"
#include "process.h"
#include "rootfs.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

enum { REQUEST_MAGIC = 0x31464c45, START = 1, STOP = 2, ARG_BYTES = 32768, ARG_LIMIT = 256, MEMBER_LIMIT = 64 };

typedef struct { uint32_t magic, operation, options; } Request;
typedef struct { int error, status; } Reply;
typedef struct { pid_t leader; int lifetime, reply, exited; } Member;

static volatile sig_atomic_t interrupted;

static void interrupt(int signal) {
    (void)signal;
    interrupted = 1;
}

static int failure(const char *message, int error) {
    fprintf(stderr, "elfrun: %s: %s\n", message, strerror(error));
    return 125;
}

static int control_socket(const char *path, int server) {
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    size_t length = strlen(path) + 1;
    if (length == 1 || length > sizeof(address.sun_path)) {
        errno = length == 1 ? EINVAL : ENAMETOOLONG;
        return -1;
    }
    memcpy(address.sun_path, path, length);
    address.sun_len = (unsigned char)(offsetof(struct sockaddr_un, sun_path) + length);
    int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    int result = fcntl(fd, F_SETFD, FD_CLOEXEC);
    if (!result && server) {
        mode_t previous = umask(077);
        result = bind(fd, (struct sockaddr *)&address, address.sun_len);
        int error = errno;
        umask(previous);
        errno = error;
    } else if (!result) {
        result = connect(fd, (struct sockaddr *)&address, address.sun_len);
    }
    if (!result) return fd;
    int error = errno;
    close(fd);
    errno = error;
    return -1;
}

static int read_exact(int fd, void *buffer, size_t size, int positional) {
    size_t done = 0;
    while (done < size) {
        ssize_t count = positional ? pread(fd, (char *)buffer + done, size - done, (off_t)done) :
                                     read(fd, (char *)buffer + done, size - done);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return count == 0 ? EPIPE : errno;
        done += (size_t)count;
    }
    return 0;
}

static void reply_and_close(int fd, int error, int status) {
    if (fd < 0) return;
    Reply reply = {error, status};
    ipc_send(fd, &reply, sizeof(reply), NULL, 0, MSG_DONTWAIT);
    close(fd);
}

static int transact(const char *control, unsigned op, FILE *args) {
    int fd = control_socket(control, 0);
    if (fd < 0) return failure("connect to instance", errno);
    int peer[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, peer)) {
        int error = errno;
        close(fd);
        return failure("create instance reply channel", error);
    }
    Request request = {REQUEST_MAGIC, op, op == START ? worker_options() : 0};
    int pack = op == START ? worker_open_aot_pack() : -1;
    const int files[] = {peer[1], args ? fileno(args) : -1, STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO, pack};
    int error = ipc_send(fd, &request, sizeof(request), files, args ? (pack >= 0 ? 6 : 5) : 1, 0) ? errno : 0;
    if (pack >= 0) close(pack);
    close(fd);
    close(peer[1]);
    Reply reply = {0};
    if (!error) error = read_exact(peer[0], &reply, sizeof(reply), 0);
    close(peer[0]);
    if (error) return failure("instance request", error);
    if (reply.error) return failure(op == START ? "launch instance worker" : "stop instance", reply.error);
    return reply.status;
}

int instance_run(const char *control, char *const arguments[]) {
    // Reserve closed standard slots before allocating the request's files.
    for (int fd = STDIN_FILENO; fd <= STDERR_FILENO; ++fd) {
        if (fcntl(fd, F_GETFD) >= 0) continue;
        if (errno != EBADF || open("/dev/null", O_RDWR | O_CLOEXEC) < 0)
            return failure("prepare instance stdio", errno);
    }
    FILE *args = tmpfile();
    if (!args) return failure("prepare instance arguments", errno);
    size_t bytes = 0;
    int error = 0;
    for (size_t i = 0; arguments[i]; ++i) {
        size_t length = strlen(arguments[i]) + 1;
        if (i == ARG_LIMIT || length > ARG_BYTES - bytes) { error = E2BIG; break; }
        if (fwrite(arguments[i], 1, length, args) != length) { error = errno; break; }
        bytes += length;
    }
    if (!error && fflush(args)) error = errno;
    int status = error ? failure("prepare instance arguments", error) : transact(control, START, args);
    fclose(args);
    return status;
}

int instance_stop(const char *control) {
    return transact(control, STOP, NULL);
}

static int start_member(Member *member, const char *worker, const Rootfs *root, int broker, int fds[5], int pack, unsigned options,
                        InstanceJobs *jobs) {
    struct stat info;
    if (fstat(fds[1], &info)) return errno;
    if (!S_ISREG(info.st_mode) || info.st_size < 2 || info.st_size > ARG_BYTES) return EINVAL;
    char payload[ARG_BYTES];
    int error = read_exact(fds[1], payload, (size_t)info.st_size, 1);
    if (error) return error;
    if (!payload[0] || payload[info.st_size - 1]) return EINVAL;
    char *args[ARG_LIMIT + 2];
    args[0] = (char *)worker;
    size_t argc = 1;
    for (char *p = payload; p < payload + info.st_size; p += strlen(p) + 1) {
        if (argc == ARG_LIMIT + 1) return E2BIG;
        args[argc++] = p;
    }
    args[argc] = NULL;
    int mount;
    int input = rootfs_open(root, args[1], &mount);
    if (input < 0) return errno;
    int lifetime[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, lifetime)) {
        error = errno;
        close(input);
        return error;
    }
    pid_t pid;
    error = worker_spawn(&pid, worker, args, input, mount, broker, lifetime[1], pack, fds + 2, options);
    close(input);
    close(lifetime[1]);
    if (!error) {
        error = instance_jobs_start(jobs, pid);
        if (error) {
            kill(-pid, SIGKILL);
            while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
        }
    }
    if (error) close(lifetime[0]);
    else *member = (Member){.leader = pid, .lifetime = lifetime[0], .reply = fds[0]};
    return error;
}

static void request_member(int control, const char *worker, const Rootfs *root, int broker, Member *members, int *stop, InstanceJobs *jobs) {
    Request request;
    int fds[6];
    size_t count;
    ssize_t size = ipc_receive(control, &request, sizeof(request), fds, 6, &count, MSG_DONTWAIT);
    if (size < 0 || !count) return;
    uid_t uid;
    gid_t gid;
    if (getpeereid(fds[0], &uid, &gid) || uid != geteuid()) {
        for (size_t i = 0; i < count; ++i) close(fds[i]);
        return;
    }
    int error = EINVAL;
    if (size == sizeof(request) && request.magic == REQUEST_MAGIC) {
        if (request.operation == STOP && count == 1 && !request.options) {
            *stop = fds[0];
            return;
        }
        if (request.operation == START && (count == 5 || (count == 6 && (request.options & WORKER_FIXED_AOT))) &&
            !(request.options & ~(WORKER_TRACE | WORKER_SYSCALL_STATS | WORKER_FIXED_AOT | WORKER_NATIVE_REBASE |
                                  WORKER_NO_WRITE_WATCH | WORKER_HOT_TRACES))) {
            size_t index = 0;
            while (index < MEMBER_LIMIT && members[index].leader) ++index;
            error = index < MEMBER_LIMIT ? start_member(&members[index], worker, root, broker, fds,
                                                        count == 6 ? fds[5] : -1, request.options, jobs) : EAGAIN;
        }
    }
    if (error) reply_and_close(fds[0], error, 125);
    for (size_t i = 1; i < count; ++i) close(fds[i]);
}

static void reap_finished(Member *member) {
    if (!member->leader) return;
    if (!member->exited) {
        siginfo_t status = {0};
        if (waitid(P_PID, (id_t)member->leader, &status, WEXITED | WNOHANG | WNOWAIT) || !status.si_pid) return;
        int code = status.si_code == CLD_EXITED ? status.si_status : 128 + status.si_status;
        reply_and_close(member->reply, 0, code);
        member->reply = -1;
        member->exited = 1;
    }
    // Native fork descendants inherit the lifetime endpoint. Keep the group
    // leader waitable until they leave so its process-group ID stays reserved.
    char byte;
    if (recv(member->lifetime, &byte, sizeof(byte), MSG_DONTWAIT) != 0) return;
    int status;
    while (waitpid(member->leader, &status, 0) < 0 && errno == EINTR) {}
    close(member->lifetime);
    *member = (Member){0};
}

static void terminate_members(Member *members) {
    for (size_t i = 0; i < MEMBER_LIMIT; ++i)
        if (members[i].leader) kill(-members[i].leader, SIGKILL);
    for (size_t i = 0; i < MEMBER_LIMIT; ++i) {
        Member *member = &members[i];
        if (!member->leader) continue;
        int status;
        pid_t result;
        do { result = waitpid(member->leader, &status, 0); } while (result < 0 && errno == EINTR);
        reply_and_close(member->reply, result < 0 ? errno : 0, result < 0 ? 125 : worker_exit_status(status));
        // All members of the group's process tree have been signalled. Their
        // lifetime endpoint closes when the last one actually exits.
        char byte;
        while (read(member->lifetime, &byte, sizeof(byte)) < 0 && errno == EINTR) {}
        close(member->lifetime);
    }
}

int instance_serve(const char *worker, const char *rootfs, const char *home, const char *path) {
    Rootfs root;
    if (rootfs_init(&root, rootfs, home, 1)) return failure("open instance mounts", errno);
    LocalNamespace local;
    int broker[2] = {-1, -1}, control = -1, stop = -1;
    InstanceJobs jobs = {.events = -1};
    int local_ready = !local_namespace_init(&local);
    int error = local_ready ? 0 : errno;
    if (!error) {
        const char *wl_sock = getenv("ELFRUN_WAYLAND_SOCK");
        if (wl_sock && *wl_sock) {
            (void)local_namespace_expose(&local, "/tmp/wayland-0", wl_sock);
            (void)local_namespace_expose(&local, "/run/user/0/wayland-0", wl_sock);
            (void)local_namespace_expose(&local, "/run/user/1000/wayland-0", wl_sock);
        }
    }
    if (!error) error = instance_jobs_init(&jobs);
    if (!error && socketpair(AF_UNIX, SOCK_DGRAM, 0, broker)) error = errno;
    struct sigaction stop_signal = {.sa_handler = interrupt}, child_signal = {.sa_handler = SIG_DFL};
    if (!error && (sigaction(SIGINT, &stop_signal, NULL) || sigaction(SIGTERM, &stop_signal, NULL) ||
                   sigaction(SIGCHLD, &child_signal, NULL))) error = errno;
    if (!error && (control = control_socket(path, 1)) < 0) error = errno;
    Member members[MEMBER_LIMIT] = {0};
    while (!error && !interrupted && stop < 0) {
        struct pollfd pollers[] = {{control, POLLIN, 0}, {broker[0], POLLIN, 0}};
        if (poll(pollers, 2, 20) < 0 && errno != EINTR) { error = errno; break; }
        instance_jobs_reap(&jobs);
        if (pollers[1].revents & POLLIN) rootfs_serve(&root, broker[0], &local, &jobs);
        if (pollers[0].revents & POLLIN) request_member(control, worker, &root, broker[1], members, &stop, &jobs);
        for (size_t i = 0; i < MEMBER_LIMIT; ++i) reap_finished(&members[i]);
    }
    if (control >= 0) close(control);
    terminate_members(members);
    instance_jobs_destroy(&jobs);
    if (control >= 0) unlink(path);
    if (broker[0] >= 0) close(broker[0]);
    if (broker[1] >= 0) close(broker[1]);
    if (local_ready) local_namespace_destroy(&local);
    rootfs_destroy(&root);
    reply_and_close(stop, error, 0);
    return error ? failure("serve instance", error) : 0;
}

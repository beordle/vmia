#include "instance.h"
#include "../posix/ipc.h"
#include "instance_jobs.h"
#include "instance_service.h"
#include "local_namespace.h"
#include "process.h"
#include "rootfs.h"
#include "core/snapshot/snapshot.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

enum { REQUEST_MAGIC = 0x31464c45, START = 1, STOP = 2, START_RESTORE = 3, MEMBER_LIMIT = 64 };
// The descriptors of a start: the reply's end, the specification, the standard streams, and for a
// restore the snapshot.
enum { START_FDS = 5, RESTORE_FDS = 6 };

typedef struct { uint32_t magic, operation; } Request;
typedef struct { int error, status; } Reply;
typedef struct { pid_t leader; int lifetime, reply, exited; } Member;

static volatile sig_atomic_t interrupted;

static void interrupt(int signal) {
    (void)signal;
    interrupted = 1;
}

static int failure(const char *message, int error) {
    fprintf(stderr, "vmia: %s: %s\n", message, strerror(error));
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

static int read_exact(int fd, void *buffer, size_t size) {
    size_t done = 0;
    while (done < size) {
        ssize_t count = read(fd, (char *)buffer + done, size - done);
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

// Sends `operation` with `files` after the reply's end, and waits for the reply.
static int transact(const char *control, unsigned operation, const int *files, size_t count) {
    int fd = control_socket(control, 0);
    if (fd < 0) return failure("connect to the instance", errno);
    int peer[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, peer)) {
        int error = errno;
        close(fd);
        return failure("create the instance's reply channel", error);
    }
    Request request = {REQUEST_MAGIC, operation};
    int sent[RESTORE_FDS] = {peer[1]};
    for (size_t i = 0; i < count; ++i) sent[i + 1] = files[i];
    int error = ipc_send(fd, &request, sizeof(request), sent, count + 1, 0) ? errno : 0;
    close(fd);
    close(peer[1]);
    Reply reply = {0};
    if (!error) error = read_exact(peer[0], &reply, sizeof(reply));
    close(peer[0]);
    if (error) return failure("instance request", error);
    if (reply.error) return failure(files ? "start the instance's worker" : "stop the instance", reply.error);
    return reply.status;
}

int instance_member(const char *control, const void *spec, size_t size, int input, int image) {
    // Reserve closed standard slots before allocating the request's files.
    for (int fd = STDIN_FILENO; fd <= STDERR_FILENO; ++fd) {
        if (fcntl(fd, F_GETFD) >= 0) continue;
        if (errno != EBADF || open("/dev/null", O_RDWR | O_CLOEXEC) < 0)
            return failure("prepare the instance's standard streams", errno);
    }
    if (size > WORKER_SPEC_BYTES) return failure("the worker's specification", E2BIG);
    FILE *file = tmpfile();
    if (!file) return failure("prepare the worker's specification", errno);
    int status;
    if (fwrite(spec, 1, size, file) != size || fflush(file)) status = failure("prepare the worker's specification", errno);
    else {
        const int files[] = {fileno(file), input, STDOUT_FILENO, STDERR_FILENO, image};
        status = transact(control, image < 0 ? START : START_RESTORE, files, image < 0 ? START_FDS - 1 : RESTORE_FDS - 1);
    }
    fclose(file);
    return status;
}

int instance_private_start(PrivateInstance *instance, const char *worker, const InstanceConfig *config) {
    *instance = (PrivateInstance){.supervisor = -1};
    strcpy(instance->directory, "/private/tmp/vmia-run.XXXXXX");
    if (!mkdtemp(instance->directory)) return errno;
    snprintf(instance->control, sizeof(instance->control), "%s/control", instance->directory);
    pid_t supervisor = fork();
    if (supervisor < 0) {
        int error = errno;
        rmdir(instance->directory);
        return error;
    }
    if (!supervisor) _exit(instance_serve(worker, config, instance->control));
    instance->supervisor = supervisor;
    // Ready once its control socket answers; a supervisor that ends first could not start.
    for (;;) {
        int fd = control_socket(instance->control, 0);
        if (fd >= 0) {
            close(fd);
            return 0;
        }
        int status;
        if (waitpid(supervisor, &status, WNOHANG) == supervisor) {
            instance->supervisor = -1;
            rmdir(instance->directory);
            return EIO;
        }
        usleep(2000);
    }
}

void instance_private_stop(PrivateInstance *instance) {
    if (instance->supervisor > 0) {
        if (transact(instance->control, STOP, NULL, 0)) kill(instance->supervisor, SIGTERM);
        while (waitpid(instance->supervisor, NULL, 0) < 0 && errno == EINTR) {}
    }
    instance->supervisor = -1;
    unlink(instance->control);
    rmdir(instance->directory);
}

static int snapshot_pid(int fd, pid_t *pid) {
    struct stat status;
    if (fstat(fd, &status)) return errno;
    if (!S_ISREG(status.st_mode) || status.st_size <= 0) return EINVAL;
    size_t size = (size_t)status.st_size;
    void *data = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (data == MAP_FAILED) return errno;
    SnapshotReader reader, section;
    uint32_t type, flags;
    int error = EINVAL;
    if (!snapshot_reader_init(&reader, data, size)) {
        while (snapshot_next(&reader, &type, &flags, &section) > 0) {
            if (type != SNAPSHOT_PROCESS) continue;
            uint32_t recorded = snapshot_get_u32(&section);
            if (!section.error && recorded > 1 && recorded <= INT32_MAX) { *pid = (pid_t)recorded; error = 0; }
            break;
        }
    }
    munmap(data, size);
    return error;
}

static int start_member(Member *member, const char *worker, int broker, const int *fds, const Request *request,
                        InstanceJobs *jobs) {
    // The worker reads its specification itself (worker_start.h); here only that it is one.
    struct stat info;
    if (fstat(fds[1], &info)) return errno;
    if (!S_ISREG(info.st_mode) || info.st_size <= 0 || info.st_size > WORKER_SPEC_BYTES) return EINVAL;
    pid_t guest = 0;
    int image = request->operation == START_RESTORE ? fds[5] : -1;
    int error = image < 0 ? 0 : snapshot_pid(image, &guest);
    if (error) return error;
    // The worker opens the program itself, through the instance's mounts.
    int lifetime[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, lifetime)) return errno;
    pid_t pid;
    error = worker_spawn(&pid, worker, broker, lifetime[1], fds[1], image, -1, fds + 2);
    close(lifetime[1]);
    if (!error) {
        error = instance_jobs_start(jobs, pid, guest);
        if (error) {
            kill(-pid, SIGKILL);
            while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
        }
    }
    if (error) close(lifetime[0]);
    else *member = (Member){.leader = pid, .lifetime = lifetime[0], .reply = fds[0]};
    return error;
}

static void request_member(int control, const char *worker, int broker, Member *members, int *stop, InstanceJobs *jobs) {
    Request request;
    int fds[RESTORE_FDS];
    size_t count;
    ssize_t size = ipc_receive(control, &request, sizeof(request), fds, RESTORE_FDS, &count, MSG_DONTWAIT);
    if (size < 0 || !count) return;
    uid_t uid;
    gid_t gid;
    if (getpeereid(fds[0], &uid, &gid) || uid != geteuid()) {
        for (size_t i = 0; i < count; ++i) close(fds[i]);
        return;
    }
    int error = EINVAL;
    if (size == sizeof(request) && request.magic == REQUEST_MAGIC) {
        if (request.operation == STOP && count == 1) {
            *stop = fds[0];
            return;
        }
        size_t expected = request.operation == START ? START_FDS : request.operation == START_RESTORE ? RESTORE_FDS : 0;
        if (expected == count) {
            size_t index = 0;
            while (index < MEMBER_LIMIT && members[index].leader) ++index;
            error = index < MEMBER_LIMIT ? start_member(&members[index], worker, broker, fds, &request, jobs) : EAGAIN;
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

// The supervisor: the instance's service (instance_service.h) in this process, and the workers it
// starts as the instance's members, each a host process of its own.
int instance_serve(const char *worker, const InstanceConfig *config, const char *path) {
    InstanceService service;
    int error = instance_service_init(&service, &config->rootfs, NULL, NULL, 0, &config->serial, config->egress);
    if (error) return failure("start the instance's service", error);
    int control = -1, stop = -1;
    struct sigaction stop_signal = {.sa_handler = interrupt}, child_signal = {.sa_handler = SIG_DFL};
    if (!error && (sigaction(SIGINT, &stop_signal, NULL) || sigaction(SIGTERM, &stop_signal, NULL) ||
                   sigaction(SIGCHLD, &child_signal, NULL))) error = errno;
    if (!error && (control = control_socket(path, 1)) < 0) error = errno;
    Member members[MEMBER_LIMIT] = {0};
    static struct pollfd pollers[2 + KERNEL_DIALS];
    while (!error && !interrupted && stop < 0) {
        pollers[0] = (struct pollfd){control, POLLIN, 0};
        size_t count = instance_service_waits(&service, pollers + 1, 1 + KERNEL_DIALS);
        if (poll(pollers, (nfds_t)(1 + count), 20) < 0 && errno != EINTR) { error = errno; break; }
        instance_service_step(&service, pollers + 1, count);
        if (pollers[0].revents & POLLIN)
            request_member(control, worker, service.broker[1], members, &stop, &service.jobs);
        for (size_t i = 0; i < MEMBER_LIMIT; ++i) reap_finished(&members[i]);
    }
    if (control >= 0) close(control);
    terminate_members(members);
    if (control >= 0) unlink(path);
    instance_service_destroy(&service);
    reply_and_close(stop, error, 0);
    return error ? failure("serve instance", error) : 0;
}

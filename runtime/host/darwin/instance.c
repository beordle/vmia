#include "instance.h"
#include "../posix/ipc.h"
#include "instance_jobs.h"
#include "instance_service.h"
#include "local_namespace.h"
#include "process.h"
#include "rootfs.h"
#include "core/snapshot/snapshot.h"
#include "host/posix/errno_map.h"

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
// A member, as the supervisor keeps it: its worker (the leader of the host process group its
// processes are in), the end of their lifetime channel, the reply's end, and, for the instance's
// first member when it has a name, the supervisor's end of the pair its commands go over.
typedef struct { pid_t leader; int lifetime, reply, exited, control; } Member;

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
    if (config->name) posix_control_forget(config->name); // the supervisor's now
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
                        InstanceJobs *jobs, int answers) {
    // The worker reads its specification itself (worker_start.h); here only that it is one.
    struct stat info;
    if (fstat(fds[1], &info)) return errno;
    if (!S_ISREG(info.st_mode) || info.st_size <= 0 || info.st_size > WORKER_SPEC_BYTES) return EINVAL;
    pid_t guest = 0;
    int image = request->operation == START_RESTORE ? fds[5] : -1;
    int error = image < 0 ? 0 : snapshot_pid(image, &guest);
    if (error) return error;
    // The worker opens the program itself, through the instance's mounts.
    int lifetime[2], control[2] = {-1, -1};
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, lifetime)) return errno;
    // The instance's commands that need the guest stopped go to this member (handed_command).
    if (answers && socketpair(AF_UNIX, SOCK_STREAM, 0, control)) {
        error = errno;
        close(lifetime[0]);
        close(lifetime[1]);
        return error;
    }
    if (control[0] >= 0) fcntl(control[0], F_SETFD, FD_CLOEXEC);
    pid_t pid;
    error = worker_spawn(&pid, worker, broker, lifetime[1], fds[1], image, control[1], fds + 2);
    close(lifetime[1]);
    if (control[1] >= 0) close(control[1]);
    if (!error) {
        error = instance_jobs_start(jobs, pid, guest);
        if (error) {
            kill(-pid, SIGKILL);
            while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
        }
    }
    if (error) {
        close(lifetime[0]);
        if (control[0] >= 0) close(control[0]);
    } else {
        *member = (Member){.leader = pid, .lifetime = lifetime[0], .reply = fds[0], .control = control[0]};
    }
    return error;
}

// Whether a member answers the instance's commands: the instance has a name, and one does.
static int answering(const Member *members) {
    for (size_t i = 0; i < MEMBER_LIMIT; ++i)
        if (members[i].leader && members[i].control >= 0) return 1;
    return 0;
}

static void request_member(int control, const char *worker, int broker, Member *members, int *stop, InstanceJobs *jobs,
                           int named) {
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
            error = index < MEMBER_LIMIT ? start_member(&members[index], worker, broker, fds, &request, jobs,
                                                         named && !answering(members))
                                         : EAGAIN;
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
    if (member->control >= 0) close(member->control);
    *member = (Member){.control = -1};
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
        if (member->control >= 0) close(member->control);
    }
}

// ---- The instance's name (core/instance/control.h) ----------------------------------------------

// The command `line` of `client` is whole. `stop` the supervisor carries out itself (*stopping),
// as it ends the instance whatever its members do; the camera is the instance's, which the
// supervisor holds; a snapshot needs the guest stopped, which only its worker can do, and goes to
// the member that answers, with the connection.
static void carry_out(int client, const char *line, Member *members, InstanceJobs *jobs, int *stopping) {
    ControlStream stream = posix_control_stream(&client);
    int attach = !strcmp(line, "camera-attach");
    if (kernel_control_is_stop(line)) {
        kernel_control_answer(&stream, 0, "");
        *stopping = 1;
    } else if (attach || !strcmp(line, "camera-detach")) {
        int error = instance_jobs_camera(jobs, attach);
        char message[CONTROL_MESSAGE_BYTES];
        snprintf(message, sizeof(message), "cannot %s the simulated camera: %s", attach ? "attach" : "detach",
                 strerror(error));
        kernel_control_answer(&stream, error ? -linux_errno_from_posix(error) : 0, message);
    } else if (!strcmp(line, "exec")) {
        kernel_control_answer(&stream, -LINUX_ENOSYS, "exec is not available on macOS yet");
    } else {
        int error = -LINUX_ESRCH;
        for (size_t i = 0; i < MEMBER_LIMIT && error == -LINUX_ESRCH; ++i)
            if (members[i].leader && !members[i].exited && members[i].control >= 0)
                error = posix_control_hand(members[i].control, client, line);
        if (error)
            kernel_control_answer(&stream, error,
                                  error == -LINUX_EAGAIN ? "the instance is busy with earlier commands"
                                  : error == -LINUX_ESRCH ? "the instance's first process has ended"
                                                          : "the instance's first process takes no commands");
    }
    close(client);
}

// The supervisor: the instance's service (instance_service.h) in this process, and the workers it
// starts as the instance's members, each a host process of its own.
int instance_serve(const char *worker, const InstanceConfig *config, const char *path) {
    InstanceService service;
    int error = instance_service_init(&service, &config->rootfs, NULL, NULL, 0, &config->serial, config->egress);
    if (error) return failure("start the instance's service", error);
    int control = -1, stop = -1, stopping = 0;
    PosixControlName *name = config->name;
    static PosixControlClients clients;
    posix_control_clients_init(&clients);
    struct sigaction stop_signal = {.sa_handler = interrupt}, child_signal = {.sa_handler = SIG_DFL};
    if (!error && (sigaction(SIGINT, &stop_signal, NULL) || sigaction(SIGTERM, &stop_signal, NULL) ||
                   sigaction(SIGCHLD, &child_signal, NULL))) error = errno;
    if (!error && (control = control_socket(path, 1)) < 0) error = errno;
    Member members[MEMBER_LIMIT];
    for (size_t i = 0; i < MEMBER_LIMIT; ++i) members[i] = (Member){.control = -1};
    // The private control socket, the name's listener and its clients, then the service's waits.
    enum { FIXED = 2 + POSIX_CONTROL_PENDING };
    static struct pollfd pollers[FIXED + 1 + KERNEL_DIALS];
    while (!error && !interrupted && stop < 0 && !stopping) {
        pollers[0] = (struct pollfd){control, POLLIN, 0};
        pollers[1] = (struct pollfd){name ? name->listener : -1, POLLIN, 0};
        posix_control_clients_waits(&clients, pollers + 2);
        size_t count = instance_service_waits(&service, pollers + FIXED, 1 + KERNEL_DIALS);
        if (poll(pollers, (nfds_t)(FIXED + count), 20) < 0 && errno != EINTR) { error = errno; break; }
        instance_service_step(&service, pollers + FIXED, count);
        if (pollers[0].revents & POLLIN)
            request_member(control, worker, service.broker[1], members, &stop, &service.jobs, name != NULL);
        for (size_t i = 0; i < POSIX_CONTROL_PENDING; ++i) {
            char line[CONTROL_LINE_BYTES];
            int client = pollers[2 + i].revents ? posix_control_clients_read(&clients, i, line) : -1;
            if (client >= 0) carry_out(client, line, members, &service.jobs, &stopping);
        }
        if (pollers[1].revents & POLLIN) posix_control_clients_accept(&clients, name->listener);
        for (size_t i = 0; i < MEMBER_LIMIT; ++i) reap_finished(&members[i]);
    }
    posix_control_clients_destroy(&clients);
    // The name goes before the members do: a new instance may take it at once.
    if (name) posix_control_release(name);
    if (control >= 0) close(control);
    terminate_members(members);
    if (control >= 0) unlink(path);
    instance_service_destroy(&service);
    reply_and_close(stop, error, 0);
    return error ? failure("serve instance", error) : 0;
}

#include "instance.h"
#include "../posix/ipc.h"
#include "instance_jobs.h"
#include "instance_service.h"
#include "guest_services.h"
#include "process.h"
#include "rootfs.h"
#include "worker_start.h"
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

enum { REQUEST_MAGIC = 0x31464c45, START = 1, STOP = 2, CAMERA_ATTACH = 3, CAMERA_DETACH = 4, MEMBER_LIMIT = 64 };
// A start's descriptors: the reply's, the start record's and the three standard streams, then, as
// Request.options says, the snapshot it restores (WORKER_RESTORE_FD), the stream and gate of its
// snapshots (WORKER_CHECKPOINT_FD, WORKER_CHECKPOINT_CONTROL_FD), and where it says it is ready
// (WORKER_READY_FD).
enum { OPTION_READY = 1u, OPTION_RESTORE = 2u, OPTION_SNAPSHOTS = 4u, OPTION_RESTORE_REMOTE = 8u,
       START_BASE_FDS = 5, START_FDS = START_BASE_FDS + 4 };

typedef struct {
    int restore, stream, gate, ready;
    int restore_remote;
} StartFds;

// Where a start's optional descriptors are among `fds` (`count` of them), as `options` says. 0, or
// EINVAL when they are not all there.
static int start_fds(unsigned options, const int *fds, size_t count, StartFds *out) {
    *out = (StartFds){-1, -1, -1, -1, 0};
    if (options & ~(OPTION_READY | OPTION_RESTORE | OPTION_SNAPSHOTS | OPTION_RESTORE_REMOTE)) return EINVAL;
    size_t at = START_BASE_FDS;
    if (options & OPTION_RESTORE) out->restore = at < count ? fds[at++] : -1;
    out->restore_remote = (options & OPTION_RESTORE_REMOTE) != 0;
    if (options & OPTION_SNAPSHOTS) {
        out->stream = at < count ? fds[at++] : -1;
        out->gate = at < count ? fds[at++] : -1;
    }
    if (options & OPTION_READY) out->ready = at < count ? fds[at++] : -1;
    return at == count ? 0 : EINVAL;
}

typedef struct { uint32_t magic, operation, options; } Request;
// The supervisor's answer: a host errno, else for a member its end as Linux's wait reports it.
typedef struct { int error, status; } Reply;
typedef struct { pid_t leader; int lifetime, reply, exited; } Member;

static volatile sig_atomic_t interrupted;

static void interrupt(int signal) {
    (void)signal;
    interrupted = 1;
}

// A member's end as Linux's wait reports it. Its worker exits with the guest's status, or dies of
// the guest's fatal signal, which has Darwin's number (darwin_guest.c, default_action).
static int linux_wait_status(int signaled, int value, int dumped) {
    if (!signaled) return (value & 0xff) << 8;
    int signal = darwin_darwin_to_linux_sig(value);
    return (signal ? signal : value) | (dumped ? 0x80 : 0);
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

static int wait_for_reply(int peer, Reply *reply, const InstanceCheckpoint *checkpoint) {
    if (checkpoint && checkpoint->publisher) {
        struct pollfd fds[] = {{peer, POLLIN, 0}, {checkpoint->launcher_gate, POLLIN, 0}};
        for (;;) {
            if (poll(fds, 2, -1) < 0) {
                if (errno == EINTR) continue;
                return errno;
            }
            if (fds[1].revents & POLLIN) {
                int error = worker_checkpoint_answer(fds[1].fd, checkpoint->publisher);
                if (error) {
                    shutdown(fds[1].fd, SHUT_RDWR);
                    fds[1].fd = -1;
                }
            } else if (fds[1].revents) {
                fds[1].fd = -1;
            }
            if (fds[0].revents) break;
        }
    }
    return read_exact(peer, reply, sizeof(*reply), 0);
}

// Sends `op` to the supervisor at `control`, with `record` (a start record's file, or -1) and the
// member's standard streams, and waits for the reply: 0 with the member's wait status in *status
// (when `status` is not NULL), or 125 with why on stderr.
static int transact(const char *control, unsigned op, int record, const int streams[3],
                    const InstanceCheckpoint *checkpoint, int ready, int32_t *status) {
    int fd = control_socket(control, 0);
    if (fd < 0) return failure("connect to instance", errno);
    int peer[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, peer)) {
        int error = errno;
        close(fd);
        return failure("create instance reply channel", error);
    }
    Request request = {REQUEST_MAGIC, op, 0};
    int files[START_FDS] = {peer[1], record, streams ? streams[0] : -1, streams ? streams[1] : -1,
                            streams ? streams[2] : -1};
    size_t count = record < 0 ? 1 : START_BASE_FDS;
    if (checkpoint && checkpoint->restore >= 0) {
        request.options |= OPTION_RESTORE;
        files[count++] = checkpoint->restore;
    } else if (checkpoint && checkpoint->restore_remote) {
        request.options |= OPTION_RESTORE_REMOTE;
    }
    if (checkpoint && checkpoint->worker_gate >= 0) {
        request.options |= OPTION_SNAPSHOTS;
        files[count++] = checkpoint->stream;
        files[count++] = checkpoint->worker_gate;
    }
    if (ready >= 0) {
        request.options |= OPTION_READY;
        files[count++] = ready;
    }
    int error = ipc_send(fd, &request, sizeof(request), files, count, 0) ? errno : 0;
    close(fd);
    close(peer[1]);
    Reply reply = {0};
    if (!error) error = wait_for_reply(peer[0], &reply, checkpoint);
    close(peer[0]);
    if (error) return failure("instance request", error);
    if (reply.error) {
        const char *operation = record >= 0 ? "launch instance worker" :
                                op == STOP ? "stop instance" : "change simulated camera";
        return failure(operation, reply.error);
    }
    if (status) *status = reply.status;
    return 0;
}

int instance_member(const char *control, const char *record, size_t size, const int streams[3],
                    const InstanceCheckpoint *checkpoint, int ready, int32_t *status) {
    // The record goes as a file, which the supervisor hands the worker (WORKER_START_FD).
    FILE *file = tmpfile();
    if (!file) return failure("prepare the worker's start record", errno);
    int error = fwrite(record, 1, size, file) != size || fflush(file) ? errno : 0;
    int result = error ? failure("prepare the worker's start record", error)
                       : transact(control, START, fileno(file), streams, checkpoint, ready, status);
    fclose(file);
    return result;
}

int instance_stop(const char *control) {
    return transact(control, STOP, -1, NULL, NULL, -1, NULL);
}

int instance_private_start(PrivateInstance *instance, const char *worker, const RootfsConfig *rootfs,
                           const InstanceSettings *settings) {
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
    if (!supervisor) _exit(instance_serve(worker, rootfs, settings, instance->control));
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
        if (transact(instance->control, STOP, -1, NULL, NULL, -1, NULL)) kill(instance->supervisor, SIGTERM);
        while (waitpid(instance->supervisor, NULL, 0) < 0 && errno == EINTR) {}
    }
    instance->supervisor = -1;
    unlink(instance->control);
    rmdir(instance->directory);
}

int instance_camera(const char *control, int present) {
    return transact(control, present ? CAMERA_ATTACH : CAMERA_DETACH, -1, NULL, NULL, -1, NULL);
}

static uint32_t read_restore_member_index(int start_fd) {
    struct stat info;
    if (fstat(start_fd, &info) || info.st_size <= 0 || info.st_size > WORKER_START_BYTES) return 0;
    char *buf = malloc((size_t)info.st_size);
    if (!buf) return 0;
    uint32_t index = 0;
    if (pread(start_fd, buf, (size_t)info.st_size, 0) == info.st_size) {
        WorkerStart ws;
        if (!worker_start_decode(buf, (size_t)info.st_size, &ws)) {
            index = ws.restore_member;
            worker_start_free(&ws);
        }
    }
    free(buf);
    return index;
}

static int snapshot_pid(int fd, int start_fd, pid_t *pid) {
    struct stat status;
    if (fstat(fd, &status)) return errno;
    if (!S_ISREG(status.st_mode) || status.st_size <= 0) return EINVAL;
    size_t size = (size_t)status.st_size;
    void *data = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (data == MAP_FAILED) return errno;
    SnapshotSession *session = calloc(1, sizeof(*session));
    int is_session = session ? snapshot_session_read(data, size, session) : -ENOMEM;
    int error = EINVAL;
    if (is_session == 1) {
        uint32_t member_idx = read_restore_member_index(start_fd);
        if (member_idx < session->members) {
            uint32_t recorded = session->member[member_idx].pid;
            if (recorded > 0 && recorded <= INT32_MAX) {
                *pid = (pid_t)recorded;
                error = 0;
            }
        }
    } else if (is_session == 0) {
        SnapshotReader reader, section;
        uint32_t type, flags;
        if (!snapshot_reader_init(&reader, data, size)) {
            while (snapshot_next(&reader, &type, &flags, &section) > 0) {
                if (type != SNAPSHOT_PROCESS) continue;
                uint32_t recorded = snapshot_get_u32(&section);
                if (!section.error && recorded > 0 && recorded <= INT32_MAX) { *pid = (pid_t)recorded; error = 0; }
                break;
            }
        }
    }
    free(session);
    munmap(data, size);
    return error;
}

static int start_member(Member *member, const char *worker, int broker, const int *fds, const StartFds *optional,
                        InstanceJobs *jobs) {
    // The start record is the worker's to read (worker_start.h): here only that it is a file of one.
    struct stat info;
    if (fstat(fds[1], &info)) return errno;
    if (!S_ISREG(info.st_mode) || info.st_size < 8 || info.st_size > WORKER_START_BYTES) return EINVAL;
    pid_t guest = 0;
    int error;
    if (optional->restore >= 0 && (error = snapshot_pid(optional->restore, fds[1], &guest))) return error;
    if (optional->restore < 0 && optional->restore_remote) {
        guest = -1;
        char *rec = malloc((size_t)info.st_size);
        if (rec) {
            if (pread(fds[1], rec, (size_t)info.st_size, 0) == info.st_size) {
                WorkerStart parsed = {0};
                if (!worker_start_decode(rec, (size_t)info.st_size, &parsed)) {
                    if (parsed.restore_member_pid > 0 && parsed.restore_member_pid <= INT32_MAX)
                        guest = (pid_t)parsed.restore_member_pid;
                    worker_start_free(&parsed);
                }
            }
            free(rec);
        }
    }
    // The worker opens the program itself, through the instance's mounts.
    int lifetime[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, lifetime)) return errno;
    pid_t pid;
    error = worker_spawn(&pid, worker, broker, lifetime[1], fds[1], optional->restore, optional->stream, optional->gate,
                         optional->ready, fds + 2);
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
    int fds[START_FDS];
    size_t count;
    ssize_t size = ipc_receive(control, &request, sizeof(request), fds, START_FDS, &count, MSG_DONTWAIT);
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
        if (count == 1 && !request.options &&
            (request.operation == CAMERA_ATTACH || request.operation == CAMERA_DETACH)) {
            error = instance_jobs_camera(jobs, request.operation == CAMERA_ATTACH);
            reply_and_close(fds[0], error, 0);
            return;
        }
        StartFds optional;
        if (request.operation == START && !start_fds(request.options, fds, count, &optional)) {
            size_t index = 0;
            while (index < MEMBER_LIMIT && members[index].leader) ++index;
            error = index < MEMBER_LIMIT ? start_member(&members[index], worker, broker, fds, &optional, jobs) : EAGAIN;
        }
    }
    if (error) reply_and_close(fds[0], error, 0);
    for (size_t i = 1; i < count; ++i) close(fds[i]);
}

static void reap_finished(Member *member) {
    if (!member->leader) return;
    if (!member->exited) {
        siginfo_t status = {0};
        if (waitid(P_PID, (id_t)member->leader, &status, WEXITED | WNOHANG | WNOWAIT) || !status.si_pid) return;
        reply_and_close(member->reply, 0,
                        linux_wait_status(status.si_code != CLD_EXITED, status.si_status, status.si_code == CLD_DUMPED));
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
        reply_and_close(member->reply, result < 0 ? errno : 0,
                        result < 0 ? 0 : WIFSIGNALED(status) ? linux_wait_status(1, WTERMSIG(status), WCOREDUMP(status))
                                                             : linux_wait_status(0, WEXITSTATUS(status), 0));
        // All members of the group's process tree have been signalled. Their
        // lifetime endpoint closes when the last one actually exits.
        char byte;
        while (read(member->lifetime, &byte, sizeof(byte)) < 0 && errno == EINTR) {}
        close(member->lifetime);
    }
}

// The supervisor: the instance's service (instance_service.h) in this process, and the workers it
// starts as the instance's members, each a host process of its own.
int instance_serve(const char *worker, const RootfsConfig *rootfs, const InstanceSettings *settings,
                   const char *path) {
    InstanceService service;
    static const HostSerialConfig no_serial;
    int error = instance_service_init(&service, rootfs, NULL, settings->serial ? settings->serial : &no_serial,
                                      settings->egress);
    if (error) return failure("start the instance's service", error);
    int control = -1, stop = -1;
    struct sigaction stop_signal = {.sa_handler = interrupt}, child_signal = {.sa_handler = SIG_DFL};
    if (!error && (sigaction(SIGINT, &stop_signal, NULL) || sigaction(SIGTERM, &stop_signal, NULL) ||
                   sigaction(SIGCHLD, &child_signal, NULL))) error = errno;
    if (!error && (control = control_socket(path, 1)) < 0) error = errno;
    Member members[MEMBER_LIMIT] = {0};
    static struct pollfd pollers[2 + INSTANCE_DIRECT_LIMIT + KERNEL_DIALS];
    while (!error && !interrupted && stop < 0) {
        pollers[0] = (struct pollfd){control, POLLIN, 0};
        size_t count = instance_service_waits(&service, pollers + 1, 1 + INSTANCE_DIRECT_LIMIT + KERNEL_DIALS);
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

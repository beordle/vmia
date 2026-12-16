#include "instance.h"
#include "host/posix/record_file.h"
#include "instance_record.h"
#include "../posix/ipc.h"
#include "checkpoint_channel.h"
#include "instance_control.h"
#include "instance_jobs.h"
#include "gpu_ipc.h"
#include "instance_service.h"
#include "guest_services.h"
#include "process.h"
#include "rootfs.h"
#include "worker_start.h"
#include "core/snapshot/snapshot.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { START = 1, STOP = 2, CAMERA_ATTACH = 3, CAMERA_DETACH = 4, FINISH = 5, MEMBER_LIMIT = 256 };
// A start's descriptors: the reply's, the start record's and the three standard streams, then, as
// DarwinInstanceRequest.options says, the snapshot it restores (WORKER_RESTORE_FD), the stream and
// gate of its snapshots (WORKER_CHECKPOINT_FD, WORKER_CHECKPOINT_CONTROL_FD), and where it says it
// is ready (WORKER_READY_FD).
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

// The supervisor's answer: a host errno, else for a member its end as Linux's wait reports it.
typedef struct { int error, status; } Reply;
typedef struct { pid_t leader; int lifetime, reply, exited; } Member;

static volatile sig_atomic_t interrupted;

static volatile sig_atomic_t interrupt_sender;

static void interrupt(int signal, siginfo_t *info, void *context) {
    (void)context;
    interrupt_sender = info && info->si_code == SI_USER ? info->si_pid : 0;
    interrupted = signal;
}

// The launcher can observe supervisor death even when no child can write.
// Neither observer needs a guest thread slot.
static void observe(KernelRecording *log, RecordKind kind, pid_t member, unsigned cause, int signal, int result) {
    if (!log) return;
    int launcher = kind == REC_SUPERVISOR_EXIT;
    instance_record(log, kind, cause, launcher ? member : getpid(), launcher ? 0 : member,
                    signal, cause == REC_HOST_INTERRUPT ? interrupt_sender : 0, result);
}

static void observe_wait(KernelRecording *log, RecordKind kind, pid_t pid, int status, int error) {
    if (error) observe(log, kind, pid, REC_HOST_WAIT_ERROR, 0, -error);
    else if (WIFSIGNALED(status))
        observe(log, kind, pid, WCOREDUMP(status) ? REC_HOST_DUMP : REC_HOST_SIGNAL, WTERMSIG(status), 0);
    else if (WIFEXITED(status)) observe(log, kind, pid, REC_HOST_EXIT, 0, WEXITSTATUS(status));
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
    int fd = darwin_instance_control_socket(control, 0);
    if (fd < 0) return failure("connect to instance", errno);
    int peer[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, peer)) {
        int error = errno;
        close(fd);
        return failure("create instance reply channel", error);
    }
    DarwinInstanceRequest request = {DARWIN_INSTANCE_MAGIC, op, 0};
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
                                (op == STOP || op == FINISH) ? "stop instance" : "change simulated camera";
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

// The private supervisor runs after fork without exec. Keep Metal and its
// compiler service in the original launcher. Only connection setup crosses
// this channel, GPU requests use the dedicated worker stream.
static void *serve_private_gpu(void *context) {
    int channel = (int)(intptr_t)context;
    for (;;) {
        int server = -1;
        size_t count;
        unsigned char request, accepted = 0;
        if (ipc_receive(channel, &request, 1, &server, 1, &count, 0) != 1) break;
        if (count == 1) {
            if (request == 1 && !darwin_gpu_server_start(server)) accepted = 1;
            else close(server);
        }
        if (ipc_send(channel, &accepted, 1, NULL, 0, 0)) break;
    }
    close(channel);
    return NULL;
}

static int instance_serve_ex(const char *worker, const RootfsConfig *rootfs, const InstanceSettings *settings,
                             const char *path, const char *restore_path, int restore_lazy, int record_fd);

// The launcher is the sole reaper. A readiness probe leaves a live child alone.
static int private_reaped(PrivateInstance *instance, int options) {
    int status = 0;
    pid_t pid;
    do { pid = waitpid(instance->supervisor, &status, options); } while (pid < 0 && errno == EINTR);
    if (!pid) return 0;
    if (instance->history) {
        observe_wait(instance->history, REC_SUPERVISOR_EXIT, instance->supervisor, status, pid < 0 ? errno : 0);
        munmap(instance->history, sizeof(*instance->history));
        instance->history = NULL;
    }
    instance->supervisor = -1;
    return 1;
}

int instance_private_start(PrivateInstance *instance, const char *worker, const RootfsConfig *rootfs,
                           const InstanceSettings *settings) {
    *instance = (PrivateInstance){.supervisor = -1};
    strcpy(instance->directory, "/private/tmp/vmia-run.XXXXXX");
    if (!mkdtemp(instance->directory)) return errno;
    snprintf(instance->control, sizeof(instance->control), "%s/control", instance->directory);
    int gpu[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, gpu)) {
        int error = errno;
        rmdir(instance->directory);
        return error;
    }
    // Pin the exact recording before fork. Never reopen a path that may
    // have been moved or replaced by the time the supervisor dies.
    int record_fd = -1, error = 0;
    if (settings && settings->record) {
        error = record_file_create(settings->record, settings->record_full, settings->record_tid, &record_fd);
        if (!error && !(instance->history = record_file_map(record_fd))) error = errno;
    }
    pid_t supervisor = -1;
    if (!error && !fcntl(gpu[0], F_SETFD, FD_CLOEXEC) && !fcntl(gpu[1], F_SETFD, FD_CLOEXEC))
        supervisor = fork();
    if (supervisor < 0) {
        if (!error) error = errno;
        if (record_fd >= 0) close(record_fd);
        if (instance->history) munmap(instance->history, sizeof(*instance->history));
        instance->history = NULL;
        close(gpu[0]);
        close(gpu[1]);
        rmdir(instance->directory);
        return error;
    }
    if (!supervisor) {
        close(gpu[0]);
        InstanceSettings child = settings ? *settings : (InstanceSettings){0};
        child.gpu_channel = gpu[1];
        if (instance->history) munmap(instance->history, sizeof(*instance->history));
        _exit(instance_serve_ex(worker, rootfs, &child, instance->control, NULL, 0, record_fd));
    }
    instance->supervisor = supervisor;
    if (record_fd >= 0) close(record_fd);
    close(gpu[1]);
    error = pthread_create(&instance->gpu_thread, NULL, serve_private_gpu, (void *)(intptr_t)gpu[0]);
    if (error) {
        close(gpu[0]);
        kill(supervisor, SIGTERM);
        private_reaped(instance, 0);
        unlink(instance->control);
        rmdir(instance->directory);
        return error;
    }
    // Ready once its control socket answers; a supervisor that ends first could not start.
    for (;;) {
        int fd = darwin_instance_control_socket(instance->control, 0);
        if (fd >= 0) {
            close(fd);
            return 0;
        }
        if (private_reaped(instance, WNOHANG)) {
            pthread_join(instance->gpu_thread, NULL);
            unlink(instance->control);
            rmdir(instance->directory);
            return EIO;
        }
        usleep(2000);
    }
}

void instance_private_stop(PrivateInstance *instance) {
    if (instance->supervisor > 0) {
        if (transact(instance->control, FINISH, -1, NULL, NULL, -1, NULL)) kill(instance->supervisor, SIGTERM);
        private_reaped(instance, 0);
        pthread_join(instance->gpu_thread, NULL);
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
    if (size >= 8 && memcmp(data, "VMIAWASM", 8) == 0) {
        *pid = 1;
        munmap(data, size);
        return 0;
    }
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
    else {
        *member = (Member){.leader = pid, .lifetime = lifetime[0], .reply = fds[0]};
        observe(jobs->history, REC_MEMBER_START, pid, REC_HOST_START, 0, 0);
    }
    return error;
}

typedef struct {
    int gate;   // supervisor end of launchd's WORKER_CHECKPOINT_CONTROL_FD
    int stream; // supervisor end of launchd's WORKER_CHECKPOINT_FD
    pthread_mutex_t lock;
} BootSnapshot;

typedef struct {
    BootSnapshot *snap;
    int reply_fd;
    int out_fd;
    uint32_t options;
} DarwinSnapshotTask;

static int write_all_exact(int fd, const void *buf, size_t len) {
    const unsigned char *p = buf;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            return errno;
        }
        p += (size_t)n;
        len -= (size_t)n;
    }
    return 0;
}

static void *darwin_snapshot_thread(void *opaque) {
    DarwinSnapshotTask *task = opaque;
    DarwinInstanceSnapshotReply reply = {0};
    BootSnapshot *snap = task->snap;
    pthread_mutex_lock(&snap->lock);
    if (snap->gate < 0 || snap->stream < 0) {
        reply.error = ENOTSUP;
        snprintf(reply.message, sizeof(reply.message), "boot-darwin snapshot channel not available");
    } else {
        const char save = CHECKPOINT_SAVE_SAME_CPU;
        if (checkpoint_channel_send(snap->gate, &save, 1)) {
            reply.error = ESRCH;
            snprintf(reply.message, sizeof(reply.message), "launchd worker is not running");
        } else {
            unsigned char *buffer = malloc(1 << 16);
            int write_err = buffer ? 0 : ENOMEM;
            int emitted = 0;
            uint32_t length = 0;
            for (;;) {
                if (checkpoint_channel_read(snap->stream, &length, sizeof(length))) {
                    reply.error = EPIPE;
                    snprintf(reply.message, sizeof(reply.message), "snapshot stream closed prematurely");
                    break;
                }
                if (!length || length == CHECKPOINT_STREAM_CANCEL) break;
                while (length) {
                    size_t count = length < (1u << 16) ? length : (1u << 16);
                    if (buffer) {
                        if (checkpoint_channel_read(snap->stream, buffer, count)) {
                            reply.error = EPIPE;
                            snprintf(reply.message, sizeof(reply.message), "snapshot stream truncated");
                            break;
                        }
                        if (!write_err) write_err = write_all_exact(task->out_fd, buffer, count);
                    } else {
                        unsigned char scratch[256];
                        size_t chunk = count < sizeof(scratch) ? count : sizeof(scratch);
                        if (checkpoint_channel_read(snap->stream, scratch, chunk)) {
                            reply.error = EPIPE;
                            break;
                        }
                        count = chunk;
                    }
                    reply.bytes += count;
                    emitted = 1;
                    length -= (uint32_t)count;
                }
                if (reply.error) break;
            }
            free(buffer);
            if (!reply.error && length == CHECKPOINT_STREAM_CANCEL) {
                uint32_t size = 0;
                char why[CHECKPOINT_REASON_MAX + 1] = "";
                if (checkpoint_channel_read(snap->stream, &size, sizeof(size)) || size > CHECKPOINT_REASON_MAX ||
                    checkpoint_channel_read(snap->stream, why, size)) {
                    reply.error = EPIPE;
                    snprintf(reply.message, sizeof(reply.message), "snapshot cancelled (stream error)");
                } else {
                    why[size] = '\0';
                    reply.error = EAGAIN;
                    snprintf(reply.message, sizeof(reply.message), "%s", why);
                }
            } else if (!reply.error) {
                uint32_t status = (write_err || !emitted) ? (uint32_t)(write_err ? write_err : EIO) : 0;
                if (checkpoint_channel_send(snap->stream, &status, sizeof(status))) {
                    reply.error = EPIPE;
                    snprintf(reply.message, sizeof(reply.message), "failed to acknowledge snapshot stream");
                } else if (status) {
                    reply.error = (int32_t)status;
                    snprintf(reply.message, sizeof(reply.message), "failed writing snapshot output");
                } else {
                    char ready = 0;
                    if (checkpoint_channel_read(snap->gate, &ready, 1) || ready != CHECKPOINT_READY) {
                        reply.error = EPROTO;
                        snprintf(reply.message, sizeof(reply.message), "unexpected checkpoint gate reply");
                    } else {
                        const char decision = (task->options & DARWIN_SNAPSHOT_STOP) ? CHECKPOINT_COMMIT : CHECKPOINT_ABORT;
                        (void)checkpoint_channel_send(snap->gate, &decision, 1);
                    }
                }
            }
        }
    }
    pthread_mutex_unlock(&snap->lock);
    (void)write_all_exact(task->reply_fd, &reply, sizeof(reply));
    close(task->out_fd);
    close(task->reply_fd);
    free(task);
    return NULL;
}

static void request_member(int control, const char *worker, int broker, Member *members, int *stop,
                           InstanceJobs *jobs, BootSnapshot *snap) {
    union {
        DarwinInstanceRequest request;
        DarwinInstanceFrameRequest frame;
        DarwinInstancePointerRequest pointer;
        DarwinInstanceKeyboardRequest keyboard;
        DarwinInstanceHidEventRequest hid_event;
        DarwinInstanceClipboardSetRequest clipboard_set;
        DarwinInstanceClipboardGetRequest clipboard_get;
        DarwinInstanceOpenUrlRequest open_url;
        DarwinInstanceResizeRequest resize;
    } packet = {0};
    int fds[START_FDS];
    size_t count;
    ssize_t size = ipc_receive(control, &packet, sizeof(packet), fds, START_FDS, &count, MSG_DONTWAIT);
    if (size < 0 || !count) return;
    uid_t uid;
    gid_t gid;
    if (getpeereid(fds[0], &uid, &gid) || uid != geteuid()) {
        for (size_t i = 0; i < count; ++i) close(fds[i]);
        return;
    }
    DarwinInstanceRequest request = packet.request;
    if (size == sizeof(packet.frame) && request.magic == DARWIN_INSTANCE_MAGIC &&
        request.operation == DARWIN_INSTANCE_DISPLAY_FRAME && count == 1 && !request.options && !packet.frame.reserved) {
        DarwinInstanceFrame frame = {0};
        int file;
        frame.error = instance_jobs_display_frame(jobs, packet.frame.previous, &frame, &file);
        ipc_send(fds[0], &frame, sizeof(frame), &file, file >= 0 ? 1 : 0, MSG_DONTWAIT);
        if (file >= 0) close(file);
        close(fds[0]);
        return;
    }
    if (size == sizeof(packet.pointer) && request.magic == DARWIN_INSTANCE_MAGIC &&
        request.operation == DARWIN_INSTANCE_POINTER && count == 1 && !request.options) {
        instance_jobs_pointer(jobs, packet.pointer.x, packet.pointer.y, packet.pointer.buttons);
        close(fds[0]);
        return;
    }
    if (size == sizeof(packet.keyboard) && request.magic == DARWIN_INSTANCE_MAGIC &&
        request.operation == DARWIN_INSTANCE_KEYBOARD && count == 1 && !request.options && !packet.keyboard.reserved) {
        instance_jobs_keyboard(jobs, packet.keyboard.report);
        close(fds[0]);
        return;
    }
    if (size == sizeof(packet.hid_event) && request.magic == DARWIN_INSTANCE_MAGIC &&
        request.operation == DARWIN_INSTANCE_HID_EVENT && count == 1 && !request.options && !packet.hid_event.reserved) {
        instance_jobs_hid_event(jobs, packet.hid_event.kind, packet.hid_event.flags,
                                packet.hid_event.x, packet.hid_event.y, packet.hid_event.z);
        close(fds[0]);
        return;
    }
    if (size == sizeof(packet.clipboard_set) && request.magic == DARWIN_INSTANCE_MAGIC &&
        request.operation == DARWIN_INSTANCE_CLIPBOARD_SET && count == 1 && !request.options) {
        uint32_t len = packet.clipboard_set.length;
        if (len <= DARWIN_INSTANCE_CLIPBOARD_MAX) {
            char buf[DARWIN_INSTANCE_CLIPBOARD_MAX];
            size_t got = 0;
            while (got < len) {
                ssize_t n = read(fds[0], buf + got, len - got);
                if (n <= 0) { if (n < 0 && errno == EINTR) continue; break; }
                got += (size_t)n;
            }
            if (got == len) instance_jobs_clipboard_set(jobs, buf, len);
        }
        char ack = 0;
        (void)write(fds[0], &ack, 1);
        close(fds[0]);
        return;
    }
    if (size == sizeof(packet.clipboard_get) && request.magic == DARWIN_INSTANCE_MAGIC &&
        request.operation == DARWIN_INSTANCE_CLIPBOARD_GET && count == 1 && !request.options && !packet.clipboard_get.reserved) {
        char buf[DARWIN_INSTANCE_CLIPBOARD_MAX];
        DarwinInstanceClipboardReply reply = {0};
        instance_jobs_clipboard_get(jobs, packet.clipboard_get.previous, &reply, buf, sizeof(buf));
        (void)write(fds[0], &reply, sizeof(reply));
        if (!reply.error && reply.length) (void)write(fds[0], buf, reply.length);
        close(fds[0]);
        return;
    }
    if (size == sizeof(packet.open_url) && request.magic == DARWIN_INSTANCE_MAGIC &&
        request.operation == DARWIN_INSTANCE_OPEN_URL_GET && count == 1 && !request.options && !packet.open_url.reserved) {
        char buf[DARWIN_INSTANCE_OPEN_URL_MAX];
        DarwinInstanceOpenUrlReply reply = {0};
        instance_jobs_open_url_get(jobs, packet.open_url.previous, &reply, buf, sizeof(buf));
        (void)write(fds[0], &reply, sizeof(reply));
        if (!reply.error && reply.length) (void)write(fds[0], buf, reply.length);
        close(fds[0]);
        return;
    }
    if (size == sizeof(packet.resize) && request.magic == DARWIN_INSTANCE_MAGIC &&
        request.operation == DARWIN_INSTANCE_DISPLAY_RESIZE && count == 1 && !request.options) {
        instance_jobs_display_resize(jobs, packet.resize.width, packet.resize.height, packet.resize.scale);
        close(fds[0]);
        return;
    }
    int error = EINVAL;
    if (size == sizeof(request) && request.magic == DARWIN_INSTANCE_MAGIC) {
        if (request.operation == DARWIN_INSTANCE_SNAPSHOT && count == 2 && !(request.options & ~DARWIN_SNAPSHOT_STOP)) {
            DarwinSnapshotTask *task = calloc(1, sizeof(*task));
            if (!task || !snap || snap->gate < 0) {
                free(task);
                DarwinInstanceSnapshotReply reply = {.error = snap && snap->gate >= 0 ? ENOMEM : ENOTSUP};
                snprintf(reply.message, sizeof(reply.message), "%s",
                         snap && snap->gate >= 0 ? "out of memory" : "snapshot only supported on boot-darwin instances");
                (void)write_all_exact(fds[0], &reply, sizeof(reply));
                close(fds[0]);
                close(fds[1]);
                return;
            }
            task->snap = snap;
            task->reply_fd = fds[0];
            task->out_fd = fds[1];
            task->options = request.options;
            pthread_t th;
            pthread_attr_t attr;
            pthread_attr_init(&attr);
            pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
            int perr = pthread_create(&th, &attr, darwin_snapshot_thread, task);
            pthread_attr_destroy(&attr);
            if (perr) {
                DarwinInstanceSnapshotReply reply = {.error = perr};
                snprintf(reply.message, sizeof(reply.message), "cannot start snapshot thread");
                (void)write_all_exact(fds[0], &reply, sizeof(reply));
                close(fds[0]);
                close(fds[1]);
                free(task);
            }
            return;
        }
        if ((request.operation == STOP || request.operation == FINISH) && count == 1 && !request.options) {
            observe(jobs->history, REC_INSTANCE_STOP, 0,
                    request.operation == STOP ? REC_HOST_CONTROL : REC_HOST_CLEANUP, 0, 0);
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

static int reap_finished(Member *member, KernelRecording *log) {
    if (!member->leader) return -1;
    int code = -1;
    if (!member->exited) {
        siginfo_t status = {0};
        if (waitid(P_PID, (id_t)member->leader, &status, WEXITED | WNOHANG | WNOWAIT) || !status.si_pid) return -1;
        int normal = status.si_code == CLD_EXITED;
        observe(log, REC_MEMBER_EXIT, member->leader,
                normal ? REC_HOST_EXIT : status.si_code == CLD_DUMPED ? REC_HOST_DUMP : REC_HOST_SIGNAL,
                normal ? 0 : status.si_status, normal ? status.si_status : 0);
        code = normal ? status.si_status : 128 + status.si_status;
        worker_commit_pending_cache();
        reply_and_close(member->reply, 0,
                        linux_wait_status(status.si_code != CLD_EXITED, status.si_status, status.si_code == CLD_DUMPED));
        member->reply = -1;
        member->exited = 1;
    }
    // Native fork descendants inherit the lifetime endpoint. Keep the group
    // leader waitable until they leave so its process-group ID stays reserved.
    char byte;
    if (recv(member->lifetime, &byte, sizeof(byte), MSG_DONTWAIT) != 0) return code;
    int status;
    while (waitpid(member->leader, &status, 0) < 0 && errno == EINTR) {}
    close(member->lifetime);
    *member = (Member){0};
    return code;
}

static void terminate_members(Member *members, KernelRecording *log) {
    for (size_t i = 0; i < MEMBER_LIMIT; ++i) {
        pid_t pid = members[i].leader;
        if (pid) {
            int result = kill(-pid, SIGKILL) ? -errno : 0;
            observe(log, REC_MEMBER_TERMINATE, pid, REC_HOST_KILL, SIGKILL, result);
        }
    }
    for (size_t i = 0; i < MEMBER_LIMIT; ++i) {
        Member *member = &members[i];
        if (!member->leader) continue;
        int status = 0;
        pid_t result;
        do { result = waitpid(member->leader, &status, 0); } while (result < 0 && errno == EINTR);
        int error = result < 0 ? errno : 0;
        if (!member->exited) observe_wait(log, REC_MEMBER_EXIT, member->leader, status, error);
        reply_and_close(member->reply, error,
                        result < 0 ? 0 : WIFSIGNALED(status) ? linux_wait_status(1, WTERMSIG(status), WCOREDUMP(status))
                                                             : linux_wait_status(0, WEXITSTATUS(status), 0));
        // All members of the group's process tree have been signalled. Their
        // lifetime endpoint closes when the last one actually exits.
        char byte;
        while (read(member->lifetime, &byte, sizeof(byte)) < 0 && errno == EINTR) {}
        close(member->lifetime);
    }
}

static int start_boot_worker(Member *member, const char *worker, int broker, const WorkerStart *start,
                             const int streams[3], const StartFds *optional, InstanceJobs *jobs) {
    char *record = NULL;
    size_t record_size = 0;
    if (worker_start_encode(start, &record, &record_size)) return ENOMEM;
    FILE *file = tmpfile();
    if (!file) {
        int err = errno;
        free(record);
        return err;
    }
    int error = 0;
    if (fwrite(record, 1, record_size, file) != record_size || fflush(file)) {
        error = errno;
    } else {
        int init_fds[START_BASE_FDS] = {-1, fileno(file), streams[0], streams[1], streams[2]};
        error = start_member(member, worker, broker, init_fds, optional, jobs);
    }
    fclose(file);
    free(record);
    return error;
}

static int probe_session_file(int fd, uint32_t *out_count, uint32_t out_pids[SNAPSHOT_SESSION_LIMIT]) {
    struct stat st;
    if (fstat(fd, &st)) return errno;
    if (!S_ISREG(st.st_mode) || st.st_size <= 0) return EINVAL;
    size_t size = (size_t)st.st_size;
    void *data = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (data == MAP_FAILED) return errno;
    if (size >= 8 && memcmp(data, "VMIAWASM", 8) == 0) {
        *out_count = 1;
        out_pids[0] = 1;
        munmap(data, size);
        return 0;
    }
    SnapshotSession *session = calloc(1, sizeof(*session));
    if (!session) {
        munmap(data, size);
        return ENOMEM;
    }
    int is_session = snapshot_session_read(data, size, session);
    int err = 0;
    if (is_session == 1 && session->members > 0 && session->members <= SNAPSHOT_SESSION_LIMIT) {
        *out_count = session->members;
        for (uint32_t i = 0; i < session->members; ++i) out_pids[i] = session->member[i].pid;
    } else if (is_session == 0) {
        *out_count = 1;
        out_pids[0] = 1;
    } else {
        err = EINVAL;
    }
    free(session);
    munmap(data, size);
    return err;
}

// The supervisor: the instance's service (instance_service.h) in this process, and the workers it
// starts as the instance's members, each a host process of its own.
static int instance_serve_ex(const char *worker, const RootfsConfig *rootfs, const InstanceSettings *settings,
                             const char *path, const char *restore_path, int restore_lazy, int record_fd) {
    int boot_darwin = rootfs->boot_darwin;
    int external_darwin_root = rootfs->external_darwin_root;
    InstanceService service;
    static const HostSerialConfig no_serial;
    int error = instance_service_init(&service, rootfs, NULL,
                                      settings && settings->serial ? settings->serial : &no_serial,
                                      settings ? settings->egress : NULL, settings && settings->gui_host);
    if (error) return failure("start the instance's service", error);
    service.jobs.start_gpu_server = darwin_gpu_server_start;
    service.jobs.gpu_channel = settings ? settings->gpu_channel : 0;
    service.jobs.record_fd = record_fd;
    if (record_fd < 0 && settings && settings->record) {
        error = record_file_create(settings->record, settings->record_full, settings->record_tid,
                                   &service.jobs.record_fd);
        if (error) {
            instance_service_destroy(&service);
            return failure("create instance recording", error);
        }
    }
    int has_upper = service.root.count >= 2 && (service.root.mounts[1].flags & ROOTFS_UPPER);
    if (external_darwin_root && !has_upper) {
        instance_service_destroy(&service);
        return failure("external Darwin root requires an upper directory (--upper)", EINVAL);
    }
    unsigned sandbox_schema = rootfs_darwin_sandbox_schema(&service.root);
    if (boot_darwin || external_darwin_root || sandbox_schema) {
        error = instance_jobs_configure_darwin(&service.jobs, boot_darwin, external_darwin_root, sandbox_schema,
                                               has_upper ? service.root.mounts[1].dir.root : -1,
                                               settings ? settings->vp_key : NULL);
        if (error) {
            instance_service_destroy(&service);
            return failure("configure Darwin platform", error);
        }
        if (getenv("ELFRUN_TRACE"))
            fprintf(stderr, "elfrun Darwin Sandbox schema=%u\n", sandbox_schema);
    }
    int control = -1, stop = -1;
    worker_set_ir_jit_cache(settings ? settings->ir_jit_cache_path : NULL);
    if (service.jobs.record_fd >= 0) service.jobs.history = record_file_map(service.jobs.record_fd);
    KernelRecording *log = service.jobs.history;
    struct sigaction stop_signal = {.sa_sigaction = interrupt, .sa_flags = SA_SIGINFO};
    struct sigaction child_signal = {.sa_handler = SIG_DFL};
    if (!error && (sigaction(SIGINT, &stop_signal, NULL) || sigaction(SIGTERM, &stop_signal, NULL) ||
                   sigaction(SIGCHLD, &child_signal, NULL))) error = errno;
    // A supervisor forked without exec can receive a process signal without
    // running a userspace handler. Observe it on the same queue as child exits.
    if (!error) {
        struct kevent changes[2];
        EV_SET(&changes[0], SIGINT, EVFILT_SIGNAL, EV_ADD | EV_CLEAR, 0, 0, NULL);
        EV_SET(&changes[1], SIGTERM, EVFILT_SIGNAL, EV_ADD | EV_CLEAR, 0, 0, NULL);
        if (kevent(service.jobs.events, changes, 2, NULL, 0, NULL) < 0) error = errno;
    }
    if (!error && path && (control = darwin_instance_control_socket(path, 1)) < 0) error = errno;
    Member members[MEMBER_LIMIT] = {0};
    int boot_gate[2] = {-1, -1}, boot_stream[2] = {-1, -1};
    BootSnapshot boot_snap = {.gate = -1, .stream = -1, .lock = PTHREAD_MUTEX_INITIALIZER};
    int restore_fd = -1;
    if (!error && boot_darwin && !interrupted) {
        if (!socketpair(AF_UNIX, SOCK_STREAM, 0, boot_gate) && !socketpair(AF_UNIX, SOCK_STREAM, 0, boot_stream)) {
            for (int i = 0; i < 2; ++i) {
                fcntl(boot_gate[i], F_SETFD, FD_CLOEXEC);
                fcntl(boot_stream[i], F_SETFD, FD_CLOEXEC);
            }
            int enabled = 1;
            setsockopt(boot_gate[0], SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
            setsockopt(boot_stream[0], SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
            boot_snap.gate = boot_gate[0];
            boot_snap.stream = boot_stream[0];
        }
        int streams[] = {-1, -1, -1};
        for (int fd = 0; fd < 3; ++fd)
            if (fcntl(fd, F_GETFD) >= 0) streams[fd] = fd;
        static const char *const darwin_window_debug[] = {"window=chunked:8", "window-fork=host"};
        if (restore_path) {
            restore_fd = open(restore_path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
            if (restore_fd < 0) {
                error = errno;
            } else {
                uint32_t member_count = 0;
                uint32_t member_pids[SNAPSHOT_SESSION_LIMIT] = {0};
                error = probe_session_file(restore_fd, &member_count, member_pids);
                if (!error && member_count > MEMBER_LIMIT) error = E2BIG;
                for (uint32_t i = 0; !error && i < member_count; ++i) {
                    WorkerStart start = {
                        .debug = {.items = (const char **)darwin_window_debug, .count = 2},
                        .user = "0:0",
                        .allow_setuid = true,
                        .gpu = RUN_GPU_OFF,
                        .audio = true,
                        .restore = true,
                        .restore_lazy = restore_lazy != 0,
                        .restore_member = i,
                        .restore_member_count = member_count,
                        .restore_member_pid = member_pids[i],
                    };
                    StartFds opt = {
                        .restore = restore_fd,
                        .stream = i == 0 ? boot_stream[1] : -1,
                        .gate = i == 0 ? boot_gate[1] : -1,
                        .ready = -1,
                        .restore_remote = 0,
                    };
                    error = start_boot_worker(&members[i], worker, service.broker[1], &start, streams, &opt, &service.jobs);
                    if (!error) {
                        static struct pollfd drain[1 + INSTANCE_DIRECT_LIMIT + KERNEL_DIALS];
                        for (int pass = 0; pass < 4; ++pass) {
                            size_t n = instance_service_waits(&service, drain, 1 + INSTANCE_DIRECT_LIMIT + KERNEL_DIALS);
                            if (poll(drain, (nfds_t)n, 0) <= 0) break;
                            instance_service_step(&service, drain, n);
                        }
                    }
                }
            }
        } else {
            const char *argv_init[] = {"/sbin/launchd"};
            WorkerStart start = {
                .argv = {.items = argv_init, .count = 1},
                .debug = {.items = (const char **)darwin_window_debug, .count = 2},
                .user = "0:0",
                .allow_setuid = true,
                .gpu = RUN_GPU_OFF,
                .audio = true,
            };
            StartFds opt = {.restore = -1, .stream = boot_stream[1], .gate = boot_gate[1], .ready = -1, .restore_remote = 0};
            error = start_boot_worker(&members[0], worker, service.broker[1], &start, streams, &opt, &service.jobs);
        }
        if (boot_gate[1] >= 0) { close(boot_gate[1]); boot_gate[1] = -1; }
        if (boot_stream[1] >= 0) { close(boot_stream[1]); boot_stream[1] = -1; }
    }
    int boot_status = -1;
    static struct pollfd pollers[2 + INSTANCE_DIRECT_LIMIT + KERNEL_DIALS];
    while (!error && !interrupted && stop < 0 && boot_status < 0) {
        pollers[0] = (struct pollfd){control, POLLIN, 0};
        size_t count = instance_service_waits(&service, pollers + 1, 1 + INSTANCE_DIRECT_LIMIT + KERNEL_DIALS);
        if (poll(pollers, (nfds_t)(1 + count), 20) < 0) {
            if (errno == EINTR) continue;
            error = errno;
            break;
        }
        instance_service_step(&service, pollers + 1, count);
        if (!interrupted && service.jobs.stop_signal) interrupted = service.jobs.stop_signal;
        if (interrupted) break;
        if (pollers[0].revents & POLLIN)
            request_member(control, worker, service.broker[1], members, &stop, &service.jobs,
                           boot_darwin ? &boot_snap : NULL);
        for (size_t i = 0; i < MEMBER_LIMIT; ++i) {
            int code = reap_finished(&members[i], log);
            if (boot_darwin && i == 0) boot_status = code;
        }
    }
    if (control >= 0) close(control);
    if (boot_gate[0] >= 0) close(boot_gate[0]);
    if (boot_stream[0] >= 0) close(boot_stream[0]);
    if (restore_fd >= 0) close(restore_fd);
    if (stop < 0)
        observe(log, REC_INSTANCE_STOP, 0, error ? REC_HOST_ERROR : interrupted ? REC_HOST_INTERRUPT : REC_HOST_BOOT_END,
                interrupted, error ? -error : interrupted ? 0 : boot_status);
    terminate_members(members, log);
    if (log) munmap(log, sizeof(*log));
    service.jobs.history = NULL;
    if (control >= 0) unlink(path);
    instance_service_destroy(&service);
    reply_and_close(stop, error, 0);
    if (error) return failure("serve instance", error);
    if (boot_darwin && stop < 0) return boot_status >= 0 ? boot_status : 128 + interrupted;
    return 0;
}

int instance_serve(const char *worker, const RootfsConfig *rootfs, const InstanceSettings *settings,
                   const char *path) {
    return instance_serve_ex(worker, rootfs, settings, path, NULL, 0, -1);
}

// The root of `vmia boot-darwin`: `rootfs` read-only, with `upper` over it, or one rootfs_init
// makes for the boot.
static RootfsConfig boot_darwin_root(const char *rootfs, const char *upper) {
    RootfsConfig config = {
        .mounts = {{.host = rootfs, .guest = "/", .flags = 0}},
        .count = 1,
        .boot_darwin = 1,
        .external_darwin_root = 1,
    };
    if (upper && *upper) {
        config.mounts[1].host = upper;
        config.mounts[1].guest = "/";
        config.mounts[1].flags = ROOTFS_WRITABLE | ROOTFS_UPPER;
        config.count = 2;
    }
    return config;
}

int instance_boot_darwin(const char *worker, const char *rootfs, const char *upper, const char *control) {
    RootfsConfig config = boot_darwin_root(rootfs, upper);
    return instance_serve_ex(worker, &config, NULL, control, NULL, 0, -1);
}

int instance_boot_darwin_restore(const char *worker, const char *rootfs, const char *upper, const char *control,
                                 const char *restore_path, int restore_lazy, const InstanceSettings *settings) {
    RootfsConfig config = boot_darwin_root(rootfs, upper);
    return instance_serve_ex(worker, &config, settings, control, restore_path, restore_lazy, -1);
}

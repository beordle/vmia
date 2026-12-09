#include "instance.h"
#include "../posix/ipc.h"
#include "instance_control.h"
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
#include <sys/wait.h>
#include <unistd.h>

enum { START = 1, STOP = 2, CAMERA_ATTACH = 3, CAMERA_DETACH = 4,
       START_CHECKPOINT = 5, START_RESTORE = 6, INSTANCE_RESTORED = 7, CAPTURE_REJECTED = 8, START_FDS = 7,
       ARG_BYTES = 32768, ARG_LIMIT = 256, MEMBER_LIMIT = 64 };

typedef struct { int error, status; } Reply;
typedef struct { pid_t leader; int lifetime, reply, exited; } Member;

static volatile sig_atomic_t interrupted;
static volatile sig_atomic_t checkpoint_gate = -1;

static void checkpoint_signal(int signal) {
    (void)signal;
    int saved = errno;
    const char request = CHECKPOINT_SAVE;
    if (checkpoint_gate >= 0) (void)write(checkpoint_gate, &request, 1);
    errno = saved;
}

static void interrupt(int signal) {
    interrupted = signal;
}

static int failure(const char *message, int error) {
    fprintf(stderr, "elfrun: %s: %s\n", message, strerror(error));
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

typedef struct {
    int image;
    int worker_gate, launcher_gate;
    const WorkerCheckpointPublisher *publisher;
} CheckpointRequest;

static int wait_for_reply(int peer, Reply *reply, const CheckpointRequest *checkpoint) {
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

static int transact(const char *control, unsigned op, FILE *args, const CheckpointRequest *checkpoint) {
    int fd = darwin_instance_control_socket(control, 0);
    if (fd < 0) return failure("connect to instance", errno);
    int peer[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, peer)) {
        int error = errno;
        close(fd);
        return failure("create instance reply channel", error);
    }
    DarwinInstanceRequest request = {DARWIN_INSTANCE_MAGIC, op, args ? worker_options() : 0};
    int image = checkpoint ? checkpoint->image : -1;
    int gate = checkpoint ? checkpoint->worker_gate : -1;
    const int files[] = {peer[1], args ? fileno(args) : -1, STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO, image, gate};
    size_t count = !args ? 1 : !checkpoint ? 5 : gate < 0 ? 6 : START_FDS;
    int error = ipc_send(fd, &request, sizeof(request), files, count, 0) ? errno : 0;
    close(fd);
    close(peer[1]);
    Reply reply = {0};
    if (!error) error = wait_for_reply(peer[0], &reply, checkpoint);
    close(peer[0]);
    if (error) return failure("instance request", error);
    if (reply.error) {
        const char *operation = args ? "launch instance worker" :
                                op == STOP ? "stop instance" : "change simulated camera";
        return failure(operation, reply.error);
    }
    return reply.status;
}

static int run_member(const char *control, char *const arguments[], unsigned operation, const CheckpointRequest *request) {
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
    int status = error ? failure("prepare instance arguments", error) : transact(control, operation, args, request);
    fclose(args);
    return status;
}

int instance_run(const char *control, char *const arguments[]) { return run_member(control, arguments, START, NULL); }

int instance_run_checkpoint(const char *control, char *const arguments[], int image,
                            const WorkerCheckpointPublisher *publisher) {
    CheckpointRequest request = {.image = image, .worker_gate = -1, .launcher_gate = -1, .publisher = publisher};
    if (!publisher) return run_member(control, arguments, START_RESTORE, &request);
    int gate[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, gate)) return failure("create checkpoint channel", errno);
    struct sigaction action = {.sa_handler = checkpoint_signal};
    sigemptyset(&action.sa_mask);
    int enabled = 1;
    if (setsockopt(gate[0], SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled)) ||
        fcntl(gate[0], F_SETFL, O_NONBLOCK) || sigaction(SIGUSR2, &action, NULL)) {
        int error = errno;
        close(gate[0]);
        close(gate[1]);
        return failure("prepare checkpoint channel", error);
    }
    checkpoint_gate = gate[0];
    request.launcher_gate = gate[0];
    request.worker_gate = gate[1];
    int result = run_member(control, arguments, START_CHECKPOINT, &request);
    checkpoint_gate = -1;
    close(gate[0]);
    close(gate[1]);
    return result;
}

int instance_stop(const char *control) {
    return transact(control, STOP, NULL, NULL);
}

int instance_private_start(PrivateInstance *instance, const char *worker, const RootfsConfig *rootfs) {
    *instance = (PrivateInstance){.supervisor = -1};
    strcpy(instance->directory, "/private/tmp/elfrun-run.XXXXXX");
    if (!mkdtemp(instance->directory)) return errno;
    snprintf(instance->control, sizeof(instance->control), "%s/control", instance->directory);
    pid_t supervisor = fork();
    if (supervisor < 0) {
        int error = errno;
        rmdir(instance->directory);
        return error;
    }
    if (!supervisor) {
        const DarwinSerialConfig serial = {0};
        _exit(instance_serve(worker, rootfs, instance->control, &serial));
    }
    instance->supervisor = supervisor;
    // Ready once its control socket answers; a supervisor that ends first could not start.
    for (;;) {
        int fd = darwin_instance_control_socket(instance->control, 0);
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
        if (transact(instance->control, STOP, NULL, NULL)) kill(instance->supervisor, SIGTERM);
        while (waitpid(instance->supervisor, NULL, 0) < 0 && errno == EINTR) {}
    }
    instance->supervisor = -1;
    unlink(instance->control);
    rmdir(instance->directory);
}

int instance_camera(const char *control, int present) {
    return transact(control, present ? CAMERA_ATTACH : CAMERA_DETACH, NULL, NULL);
}

int instance_restored(const char *control) { return transact(control, INSTANCE_RESTORED, NULL, NULL); }

int instance_capture_rejected(const char *control) { return transact(control, CAPTURE_REJECTED, NULL, NULL); }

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

static int spawn_member(Member *member, const char *worker, char *const args[], int broker, int reply,
                        int image, int gate, const int streams[3], unsigned options, pid_t guest, InstanceJobs *jobs) {
    // The worker opens the program itself, through the instance's mounts.
    int lifetime[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, lifetime)) return errno;
    pid_t pid;
    int error = worker_spawn(&pid, worker, args, broker, lifetime[1], image, gate, streams, options);
    close(lifetime[1]);
    if (!error) {
        error = instance_jobs_start(jobs, pid, guest);
        if (error) {
            kill(-pid, SIGKILL);
            while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
        }
    }
    if (error) close(lifetime[0]);
    else *member = (Member){.leader = pid, .lifetime = lifetime[0], .reply = reply};
    return error;
}

static int start_member(Member *member, const char *worker, int broker, int fds[START_FDS],
                        const DarwinInstanceRequest *request, InstanceJobs *jobs) {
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
    pid_t guest = 0;
    if (request->operation == START_RESTORE && (error = snapshot_pid(fds[5], &guest))) return error;
    int image = request->operation == START ? -1 : fds[5];
    int gate = request->operation == START_CHECKPOINT ? fds[6] : -1;
    return spawn_member(member, worker, args, broker, fds[0], image, gate, fds + 2, request->options, guest, jobs);
}

static void request_member(int control, const char *worker, int broker, Member *members, int *stop, InstanceJobs *jobs) {
    union {
        DarwinInstanceRequest request;
        DarwinInstanceFrameRequest frame;
        DarwinInstancePointerRequest pointer;
        DarwinInstanceKeyboardRequest keyboard;
        DarwinInstanceClipboardSetRequest clipboard_set;
        DarwinInstanceClipboardGetRequest clipboard_get;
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
    if (size == sizeof(packet.resize) && request.magic == DARWIN_INSTANCE_MAGIC &&
        request.operation == DARWIN_INSTANCE_DISPLAY_RESIZE && count == 1 && !request.options) {
        instance_jobs_display_resize(jobs, packet.resize.width, packet.resize.height, packet.resize.scale);
        close(fds[0]);
        return;
    }
    int error = EINVAL;
    if (size == sizeof(request) && request.magic == DARWIN_INSTANCE_MAGIC) {
        if (request.operation == STOP && count == 1 && !request.options) {
            *stop = fds[0];
            return;
        }
        if (count == 1 && !request.options &&
            (request.operation == CAMERA_ATTACH || request.operation == CAMERA_DETACH)) {
            error = instance_jobs_camera(jobs, request.operation == CAMERA_ATTACH);
            reply_and_close(fds[0], error, error ? 125 : 0);
            return;
        }
        if (count == 1 && !request.options && request.operation == INSTANCE_RESTORED) {
            reply_and_close(fds[0], 0, jobs->restored ? 0 : 3);
            return;
        }
        if (count == 1 && !request.options && request.operation == CAPTURE_REJECTED) {
            reply_and_close(fds[0], 0, jobs->capture_rejected ? 0 : 3);
            jobs->capture_rejected = 0;
            return;
        }
        size_t expected = request.operation == START ? 5 : request.operation == START_RESTORE ? 6 :
                          request.operation == START_CHECKPOINT ? START_FDS : 0;
        if (expected == count && !(request.options & ~WORKER_OPTIONS)) {
            size_t index = 0;
            while (index < MEMBER_LIMIT && members[index].leader) ++index;
            error = index < MEMBER_LIMIT ? start_member(&members[index], worker, broker, fds, &request, jobs) : EAGAIN;
        }
    }
    if (error) reply_and_close(fds[0], error, 125);
    for (size_t i = 1; i < count; ++i) close(fds[i]);
}

static int reap_finished(Member *member) {
    if (!member->leader) return -1;
    int code = -1;
    if (!member->exited) {
        siginfo_t status = {0};
        if (waitid(P_PID, (id_t)member->leader, &status, WEXITED | WNOHANG | WNOWAIT) || !status.si_pid) return -1;
        code = status.si_code == CLD_EXITED ? status.si_status : 128 + status.si_status;
        reply_and_close(member->reply, 0, code);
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

// The supervisor's egress setting, for the service's dials: ELFRUN_EGRESS, or the desktop's
// VMIA_PROXY, whose socks5h:// is socks5:// here (darwin_guest.c reads it the same way).
static const char *supervisor_egress(char *desktop, size_t capacity) {
    const char *setting = getenv("ELFRUN_EGRESS");
    const char *proxy = getenv("VMIA_PROXY");
    if (setting || !proxy || strlen(proxy) >= capacity) return setting;
    strcpy(desktop, proxy);
    if (!strncmp(desktop, "socks5h://", 10)) memmove(desktop + 6, desktop + 7, strlen(desktop + 7) + 1);
    return desktop;
}

// The supervisor: the instance's service (instance_service.h) in this process, and the workers it
// starts as the instance's members, each a host process of its own.
static int serve_instance(const char *worker, const RootfsConfig *rootfs, const char *path,
                          const DarwinSerialConfig *serial) {
    int boot_darwin = rootfs->boot_darwin;
    int external_darwin_root = rootfs->external_darwin_root;
    int streams[] = {-1, -1, -1};
    if (boot_darwin)
        for (int fd = 0; fd < 3; ++fd)
            if (fcntl(fd, F_GETFD) >= 0) streams[fd] = fd;
    InstanceService service;
    char desktop[600];
    int error = instance_service_init(&service, rootfs, boot_darwin ? NULL : getenv("ELFRUN_INSTANCE_TMP"), NULL, 0,
                                      serial, supervisor_egress(desktop, sizeof(desktop)));
    if (error) return failure("start the instance's service", error);
    if (external_darwin_root && !service.root.mounts[ROOT_UPPER_MOUNT].present) {
        instance_service_destroy(&service);
        return failure("external Darwin root requires the ELFRUN_ROOT_UPPER overlay", EINVAL);
    }
    unsigned sandbox_schema = rootfs_darwin_sandbox_schema(&service.root);
    if (boot_darwin || external_darwin_root || sandbox_schema) {
        error = instance_jobs_configure_darwin(&service.jobs, boot_darwin, external_darwin_root, sandbox_schema);
        if (getenv("ELFRUN_TRACE"))
            fprintf(stderr, "elfrun Darwin Sandbox schema=%u\n", sandbox_schema);
    }
    int control = -1, stop = -1;
    const char *wl_sock = getenv("ELFRUN_WAYLAND_SOCK");
    if (!error && wl_sock && *wl_sock) {
        LocalNamespace *local = &service.local;
        (void)local_namespace_expose(local, "/tmp/wayland-0", wl_sock);
        (void)local_namespace_expose(local, "/run/user/0/wayland-0", wl_sock);
        (void)local_namespace_expose(local, "/run/user/1000/wayland-0", wl_sock);
        const char *gpu_sock = getenv("ELFRUN_VIRGL_SOCK");
        const char *tray_sock = getenv("ELFRUN_TRAY_SOCK");
        if (gpu_sock && *gpu_sock)
            error = local_namespace_expose(local, "/tmp/vmia-virgl", gpu_sock);
        if (!error && tray_sock && *tray_sock)
            error = local_namespace_expose(local, "/tmp/vmia-tray", tray_sock);
    }
    struct sigaction stop_signal = {.sa_handler = interrupt}, child_signal = {.sa_handler = SIG_DFL};
    if (!error && (sigaction(SIGINT, &stop_signal, NULL) || sigaction(SIGTERM, &stop_signal, NULL) ||
                   sigaction(SIGCHLD, &child_signal, NULL))) error = errno;
    if (!error && path && (control = darwin_instance_control_socket(path, 1)) < 0) error = errno;
    Member members[MEMBER_LIMIT] = {0};
    if (!error && boot_darwin && !interrupted) {
        char *args[] = {(char *)worker, "/sbin/launchd", NULL};
        error = spawn_member(&members[0], worker, args, service.broker[1], -1, -1, -1, streams,
                             worker_options() | WORKER_DARWIN_INIT, 0, &service.jobs);
    }
    int boot_status = -1;
    static struct pollfd pollers[3 + KERNEL_DIALS];
    while (!error && !interrupted && stop < 0 && boot_status < 0) {
        pollers[0] = (struct pollfd){control, POLLIN, 0};
        size_t count = instance_service_waits(&service, pollers + 1, 2 + KERNEL_DIALS);
        if (poll(pollers, (nfds_t)(1 + count), 20) < 0 && errno != EINTR) { error = errno; break; }
        instance_service_step(&service, pollers + 1, count);
        if (pollers[0].revents & POLLIN)
            request_member(control, worker, service.broker[1], members, &stop, &service.jobs);
        for (size_t i = 0; i < MEMBER_LIMIT; ++i) {
            int code = reap_finished(&members[i]);
            if (boot_darwin && i == 0) boot_status = code;
        }
    }
    if (control >= 0) close(control);
    terminate_members(members);
    if (control >= 0) unlink(path);
    instance_service_destroy(&service);
    reply_and_close(stop, error, 0);
    if (error) return failure("serve instance", error);
    if (boot_darwin && stop < 0) return boot_status >= 0 ? boot_status : 128 + interrupted;
    return 0;
}

int instance_boot_darwin(const char *worker, const char *rootfs, const char *control) {
    RootfsConfig config = {.root = rootfs, .boot_darwin = 1, .external_darwin_root = 1};
    return serve_instance(worker, &config, control, NULL);
}

int instance_serve(const char *worker, const RootfsConfig *rootfs, const char *path,
                   const DarwinSerialConfig *serial) {
    return serve_instance(worker, rootfs, path, serial);
}

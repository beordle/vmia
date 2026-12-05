#include "instance.h"
#include "../core/dns.h"
#include "instance_control.h"
#include "ipc.h"
#include "instance_jobs.h"
#include "local_namespace.h"
#include "process.h"
#include "rootfs.h"
#include "session.h"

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
#include <time.h>
#include <unistd.h>

enum { ARG_BYTES = 32768, ARG_LIMIT = 256, MEMBER_LIMIT = 64 };

typedef struct {
    DarwinSession *control;
    int image, restoring, error;
    char temporary[ROOTFS_PATH_MAX], destination[ROOTFS_PATH_MAX];
} InstanceCheckpoint;

typedef struct {
    pid_t leader;
    int lifetime, reply, exited, terminal, status;
    InstanceCheckpoint *checkpoint;
} Member;

static volatile sig_atomic_t interrupted;
static volatile sig_atomic_t terminal_reply = -1;
static DarwinSession *freeze_control;

static void request_checkpoint(int signal) {
    (void)signal;
    if (freeze_control) darwin_session_control_freeze(freeze_control);
}

static void interrupt(int signal) {
    (void)signal;
    interrupted = 1;
}

static void relay_terminal_signal(int signal) {
    int saved_errno = errno;
    unsigned char byte = (unsigned char)signal;
    if (terminal_reply >= 0) send(terminal_reply, &byte, sizeof(byte), MSG_DONTWAIT);
    errno = saved_errno;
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
    InstanceReply reply = {error, status};
    ipc_send(fd, &reply, sizeof(reply), NULL, 0, MSG_DONTWAIT);
    close(fd);
}

static int transact(const char *control, unsigned op, FILE *args) {
    int fd = instance_control_socket(control, 0);
    if (fd < 0) return failure("connect to instance", errno);
    int peer[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, peer)) {
        int error = errno;
        close(fd);
        return failure("create instance reply channel", error);
    }
    int error = 0;
    if (op == INSTANCE_START_TTY) {
        int enabled = 1;
        struct sigaction action = {.sa_handler = relay_terminal_signal};
        sigemptyset(&action.sa_mask);
        terminal_reply = peer[0];
        if (setsockopt(peer[0], SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled)) ||
            sigaction(SIGINT, &action, NULL) || sigaction(SIGQUIT, &action, NULL)) error = errno;
    }
    InstanceRequest request = {INSTANCE_REQUEST_MAGIC, op, args ? worker_options() : 0};
    int pack = args && !error ? worker_open_aot_pack() : -1;
    int perf = args && !error ? worker_perf_channel() : -1;
    int files[7] = {peer[1], args ? fileno(args) : -1, STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO};
    size_t file_count = args ? 5 : 1;
    if (pack >= 0) files[file_count++] = pack;
    if (perf >= 0) {
        files[file_count++] = perf;
        request.options |= WORKER_PERF;
    }
    if (!error && ipc_send(fd, &request, sizeof(request), files, file_count, 0)) error = errno;
    if (pack >= 0) close(pack);
    close(fd);
    close(peer[1]);
    InstanceReply reply = {0};
    if (!error) error = read_exact(peer[0], &reply, sizeof(reply), 0);
    terminal_reply = -1;
    close(peer[0]);
    if (error) return failure("instance request", error);
    if (reply.error) return failure(args ? "launch instance worker" : "stop instance", reply.error);
    return reply.status;
}

int instance_run(const char *control, char *const arguments[], int terminal) {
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
    unsigned op = terminal ? INSTANCE_START_TTY : INSTANCE_START;
    int status = error ? failure("prepare instance arguments", error) : transact(control, op, args);
    fclose(args);
    return status;
}

static int transact_checkpoint(const char *path, unsigned operation, unsigned options, int args, int image, int session) {
    int control = instance_control_socket(path, 0);
    if (control < 0) return failure("connect to desktop instance", errno);
    int peer[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, peer)) {
        int error = errno;
        close(control);
        return failure("prepare desktop checkpoint reply", error);
    }
    InstanceRequest request = {INSTANCE_REQUEST_MAGIC, operation, options};
    int files[] = {peer[1], args, STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO, image, session};
    int error = ipc_send(control, &request, sizeof(request), files, 7, 0) ? errno : 0;
    close(control);
    close(peer[1]);
    InstanceReply reply = {0};
    if (!error) error = read_exact(peer[0], &reply, sizeof(reply), 0);
    close(peer[0]);
    if (error || reply.error) return failure("desktop checkpoint request", error ? error : reply.error);
    return reply.status;
}

int instance_run_session(const char *control, const char *snapshot, char *const arguments[], int saving, unsigned options,
                         const char *guest_env) {
    char path[ROOTFS_PATH_MAX], temporary[ROOTFS_PATH_MAX] = "";
    int length;
    if (*snapshot == '/') length = snprintf(path, sizeof(path), "%s", snapshot);
    else {
        char cwd[ROOTFS_PATH_MAX];
        if (!getcwd(cwd, sizeof(cwd))) return failure("resolve snapshot path", errno);
        length = snprintf(path, sizeof(path), "%s/%s", cwd, snapshot);
    }
    if (length <= 0 || (size_t)length >= sizeof(path)) return failure("snapshot path", ENAMETOOLONG);
    int image;
    if (saving) {
        length = snprintf(temporary, sizeof(temporary), "%s.tmp.XXXXXX", path);
        if (length < 0 || (size_t)length >= sizeof(temporary)) return failure("snapshot path", ENAMETOOLONG);
        image = mkstemp(temporary);
    } else image = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (image < 0) return failure("open desktop snapshot", errno);
    char shared[] = "/tmp/vmia-instance-checkpoint.XXXXXX";
    int fd = mkstemp(shared);
    int error = fd < 0 ? errno : 0, result = 125;
    if (fd >= 0) unlink(shared);
    if (!error) error = darwin_session_control_create(fd, &freeze_control);
    FILE *args = !error ? tmpfile() : NULL;
    if (!error && !args) error = errno;
    if (!error && (fwrite(temporary, 1, strlen(temporary) + 1, args) != strlen(temporary) + 1 ||
                   fwrite(path, 1, strlen(path) + 1, args) != strlen(path) + 1 ||
                   fwrite(guest_env, 1, strlen(guest_env) + 1, args) != strlen(guest_env) + 1)) error = errno;
    size_t bytes = strlen(temporary) + strlen(path) + strlen(guest_env) + 3;
    for (unsigned i = 0; !error && arguments[i]; ++i) {
        size_t size = strlen(arguments[i]) + 1;
        if (i == ARG_LIMIT || size > ARG_BYTES - bytes) error = E2BIG;
        else if (fwrite(arguments[i], 1, size, args) != size) error = errno;
        bytes += size;
    }
    if (!error && fflush(args)) error = errno;
    if (!error && saving) {
        struct sigaction action = {.sa_handler = request_checkpoint};
        sigemptyset(&action.sa_mask);
        if (sigaction(SIGUSR2, &action, NULL)) error = errno;
    }
    if (!error) result = transact_checkpoint(control, saving ? INSTANCE_SESSION_SAVE : INSTANCE_SESSION_RESTORE,
                                             options | (worker_options() & WORKER_TRACE), fileno(args), image, fd);
    if (error) result = failure("prepare desktop checkpoint", error);
    if (args) fclose(args);
    if (freeze_control) {
        DarwinSession *old_control = freeze_control;
        freeze_control = NULL;
        darwin_session_control_destroy(old_control);
    }
    if (fd >= 0) close(fd);
    close(image);
    if (saving) unlink(temporary);
    return result;
}

int instance_stop(const char *control) {
    return transact(control, INSTANCE_STOP, NULL);
}

static int start_member(Member *member, const char *worker, const Rootfs *root, int broker, int fds[5], int pack, int perf, unsigned options,
                        InstanceJobs *jobs, int terminal, LocalNamespace *local, InstanceCheckpoint *checkpoint, int control_fd) {
    struct stat info;
    if (fstat(fds[1], &info)) return errno;
    if (!S_ISREG(info.st_mode) || info.st_size < 2 || info.st_size > ARG_BYTES) return EINVAL;
    char payload[ARG_BYTES];
    int error = read_exact(fds[1], payload, (size_t)info.st_size, 1);
    if (error) return error;
    if (payload[info.st_size - 1]) return EINVAL;
    char *arguments = payload;
    const char *guest_env = NULL;
    if (checkpoint) {
        size_t first = strlen(payload) + 1;
        if (first >= (size_t)info.st_size || first > sizeof(checkpoint->temporary)) return EINVAL;
        size_t second = strlen(payload + first) + 1;
        if (second > sizeof(checkpoint->destination) || first + second >= (size_t)info.st_size) return EINVAL;
        memcpy(checkpoint->temporary, payload, first);
        memcpy(checkpoint->destination, payload + first, second);
        arguments += first + second;
        guest_env = arguments;
        size_t environment = strlen(guest_env) + 1;
        if (environment > WORKER_GUEST_ENV_BYTES || first + second + environment >= (size_t)info.st_size) return EINVAL;
        arguments += environment;
        if (!checkpoint->restoring) {
            struct stat opened, named;
            if (fstat(checkpoint->image, &opened) || lstat(checkpoint->temporary, &named)) return errno;
            if (opened.st_dev != named.st_dev || opened.st_ino != named.st_ino || !checkpoint->destination[0]) return EINVAL;
        }
    }
    if (!*arguments) return EINVAL;
    char *args[ARG_LIMIT + 2];
    args[0] = (char *)worker;
    size_t argc = 1;
    for (char *p = arguments; p < payload + info.st_size; p += strlen(p) + 1) {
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
    if (checkpoint) error = local_checkpoint_begin(local, checkpoint->image, checkpoint->restoring);
    int lease_started = checkpoint && !error;
    if (!error) {
        int image = checkpoint ? checkpoint->image : -1;
        error = worker_spawn(&pid, worker, args, input, mount, broker, lifetime[1], pack, perf, image, control_fd,
                             fds + 2, options, guest_env);
    }
    close(input);
    close(lifetime[1]);
    if (!error) {
        error = instance_jobs_start(jobs, pid);
        if (!error && terminal) error = instance_jobs_attach_stdio(jobs, pid, fds[2], lifetime[0]);
        if (error) {
            kill(-pid, SIGKILL);
            while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
        }
    }
    if (error) {
        close(lifetime[0]);
        if (lease_started) local_checkpoint_finish(local, checkpoint->image, checkpoint->restoring, 0);
    } else *member = (Member){.leader = pid, .lifetime = lifetime[0], .reply = fds[0], .terminal = terminal,
                              .checkpoint = checkpoint};
    return error;
}

static void reply_export_item(int reply_fd, const Rootfs *root, const char *path, size_t length) {
    int error = EINVAL, file = -1;
    if (length > 1 && path[0] == '/' && memchr(path, 0, length) == path + length - 1) {
        RootfsReply reply;
        error = rootfs_query(root, ROOTFS_OPEN, ROOTFS_ROOT, path, ROOTFS_ROOT, "",
                             O_RDONLY | O_NONBLOCK | O_NOFOLLOW, 0, &reply, &file);
        if (!error) {
            struct stat info;
            if (fstat(file, &info) != 0) error = errno;
            else if (!S_ISREG(info.st_mode) && !S_ISDIR(info.st_mode)) error = EINVAL;
        }
    }
    InstanceReply reply = {.error = error};
    ipc_send(reply_fd, &reply, sizeof(reply), &file, !error, MSG_DONTWAIT);
    if (file >= 0) close(file);
    close(reply_fd);
}

static void request_member(int control, const char *worker, const Rootfs *root, int broker, Member *members, int *stop,
                           InstanceJobs *jobs, LocalNamespace *local, int allow_file_exports) {
    struct {
        InstanceRequest header;
        char path[ROOTFS_PATH_MAX];
    } message;
    int fds[7];
    size_t count;
    ssize_t size = ipc_receive(control, &message, sizeof(message), fds, 7, &count, MSG_DONTWAIT);
    if (size < 0 || !count) return;
    uid_t uid;
    gid_t gid;
    if (getpeereid(fds[0], &uid, &gid) || uid != geteuid()) {
        for (size_t i = 0; i < count; ++i) close(fds[i]);
        return;
    }
    InstanceRequest request = {0};
    if (size >= (ssize_t)sizeof(request)) request = message.header;
    if (request.magic == INSTANCE_REQUEST_MAGIC && request.operation == INSTANCE_OPEN_EXPORT &&
        allow_file_exports && count == 1 && !request.options && size > (ssize_t)sizeof(request)) {
        reply_export_item(fds[0], root, message.path, (size_t)size - sizeof(request));
        return;
    }
    int error = EINVAL;
    if (size == sizeof(request) && request.magic == INSTANCE_REQUEST_MAGIC) {
        if (request.operation == INSTANCE_STOP && count == 1 && !request.options) {
            *stop = fds[0];
            return;
        }
        size_t required = 5 + !!(request.options & WORKER_PERF);
        if ((request.operation == INSTANCE_SESSION_SAVE || request.operation == INSTANCE_SESSION_RESTORE) &&
            count == 7 && !(request.options & ~(WORKER_TRACE | WORKER_SESSION_EAGER | WORKER_SESSION_PAGER_STATS))) {
            size_t index = 0;
            while (index < MEMBER_LIMIT && members[index].leader) ++index;
            InstanceCheckpoint *checkpoint = index < MEMBER_LIMIT ? calloc(1, sizeof(*checkpoint)) : NULL;
            error = checkpoint ? 0 : (index < MEMBER_LIMIT ? ENOMEM : EAGAIN);
            if (!error) {
                checkpoint->restoring = request.operation == INSTANCE_SESSION_RESTORE;
                checkpoint->image = fcntl(fds[5], F_DUPFD_CLOEXEC, 0);
                if (checkpoint->image < 0) error = errno;
                if (!error) error = darwin_session_control_import(fds[6], &checkpoint->control);
                unsigned mode = (checkpoint->restoring ? WORKER_SESSION_RESTORE : WORKER_SESSION_SAVE) | request.options;
                if (!error) error = start_member(&members[index], worker, root, broker, fds, -1, -1,
                                                  mode | WORKER_FIXED_NATIVE, jobs, 0, local, checkpoint, fds[6]);
                if (error) {
                    if (checkpoint->control) darwin_session_control_destroy(checkpoint->control);
                    if (checkpoint->image >= 0) close(checkpoint->image);
                    free(checkpoint);
                }
            }
        } else if ((request.operation == INSTANCE_START || request.operation == INSTANCE_START_TTY) &&
            (count == required || (count == required + 1 && (request.options & WORKER_FIXED_AOT))) &&
            !(request.options & ~(WORKER_TRACE | WORKER_SYSCALL_STATS | WORKER_FIXED_AOT | WORKER_NATIVE_REBASE |
                                  WORKER_NO_WRITE_WATCH | WORKER_HOT_TRACES | WORKER_TRACE_FILE_IO | WORKER_PERF))) {
            int perf = request.options & WORKER_PERF ? fds[count - 1] : -1;
            int pack = count > required ? fds[5] : -1;
            size_t index = 0;
            while (index < MEMBER_LIMIT && members[index].leader) ++index;
            error = index < MEMBER_LIMIT ? start_member(&members[index], worker, root, broker, fds,
                                                        pack, perf, request.options, jobs,
                                                        request.operation == INSTANCE_START_TTY, local, NULL, -1) : EAGAIN;
        }
    }
    if (error) reply_and_close(fds[0], error, 125);
    for (size_t i = 1; i < count; ++i) close(fds[i]);
}

static void finish_checkpoint(Member *member, LocalNamespace *local, int clean) {
    InstanceCheckpoint *checkpoint = member->checkpoint;
    if (!checkpoint) return;
    int committed = clean && darwin_session_committed(checkpoint->control);
    local_checkpoint_finish(local, checkpoint->image, checkpoint->restoring, committed);
    int error = checkpoint->error;
    if (!error && !checkpoint->restoring && clean && !darwin_session_saved(checkpoint->control)) error = EINVAL;
    reply_and_close(member->reply, error, error ? 125 : member->status);
    darwin_session_control_destroy(checkpoint->control);
    close(checkpoint->image);
    free(checkpoint);
    member->checkpoint = NULL;
}

static void reap_finished(Member *member, InstanceJobs *jobs, LocalNamespace *local) {
    if (!member->leader) return;
    if (!member->exited) {
        InstanceCheckpoint *checkpoint = member->checkpoint;
        if (checkpoint) {
            int error = darwin_session_service(checkpoint->control, checkpoint->image, checkpoint->temporary,
                                               checkpoint->destination, 0);
            if (error) checkpoint->error = error;
        }
        siginfo_t status = {0};
        if (waitid(P_PID, (id_t)member->leader, &status, WEXITED | WNOHANG | WNOWAIT) || !status.si_pid) {
            if (member->terminal) {
                unsigned char signals[16];
                ssize_t count = recv(member->reply, signals, sizeof(signals), MSG_DONTWAIT);
                for (ssize_t i = 0; i < count; ++i)
                    if (signals[i] == SIGINT || signals[i] == SIGQUIT)
                        instance_jobs_signal_foreground(jobs, member->leader, signals[i]);
            }
            return;
        }
        int code = status.si_code == CLD_EXITED ? status.si_status : 128 + status.si_status;
        member->status = code;
        if (!checkpoint) {
            reply_and_close(member->reply, 0, code);
            member->reply = -1;
        }
        member->exited = 1;
    }
    // Native fork descendants inherit the lifetime endpoint. Keep the group
    // leader waitable until they leave so its process-group ID stays reserved.
    char byte;
    if (recv(member->lifetime, &byte, sizeof(byte), MSG_DONTWAIT) != 0) return;
    int status;
    while (waitpid(member->leader, &status, 0) < 0 && errno == EINTR) {}
    close(member->lifetime);
    finish_checkpoint(member, local, 1);
    *member = (Member){0};
}

static void terminate_members(Member *members, LocalNamespace *local) {
    for (size_t i = 0; i < MEMBER_LIMIT; ++i)
        if (members[i].leader) kill(-members[i].leader, SIGKILL);
    for (size_t i = 0; i < MEMBER_LIMIT; ++i) {
        Member *member = &members[i];
        if (!member->leader) continue;
        if (member->checkpoint) { member->status = 125; finish_checkpoint(member, local, 0); }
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
    VmiaDns *dns;
    int error = vmia_network_start(&dns);
    if (error) return failure("start instance networking", error);
    Rootfs root;
    if (rootfs_init(&root, rootfs, home, 1, getenv("ELFRUN_INSTANCE_TMP"))) {
        error = errno;
        vmia_dns_stop(dns);
        return failure("open instance mounts", error);
    }
    LocalNamespace local;
    int broker[2] = {-1, -1}, control = -1, stop = -1;
    InstanceJobs jobs = {.events = -1};
    int local_ready = !local_namespace_init(&local);
    error = local_ready ? 0 : errno;
    const char *wl_sock = getenv("ELFRUN_WAYLAND_SOCK");
    if (!error) {
        if (wl_sock && *wl_sock) {
            (void)local_namespace_expose(&local, "/tmp/wayland-0", wl_sock);
            (void)local_namespace_expose(&local, "/run/user/0/wayland-0", wl_sock);
            (void)local_namespace_expose(&local, "/run/user/1000/wayland-0", wl_sock);
            const char *gpu_sock = getenv("ELFRUN_VIRGL_SOCK");
            if (gpu_sock && *gpu_sock)
                error = local_namespace_expose(&local, "/tmp/vmia-virgl", gpu_sock);
            const char *tray_sock = getenv("ELFRUN_TRAY_SOCK");
            if (!error && tray_sock && *tray_sock)
                error = local_namespace_expose(&local, "/tmp/vmia-tray", tray_sock);
        }
    }
    if (!error) error = instance_jobs_init(&jobs);
    if (!error && socketpair(AF_UNIX, SOCK_DGRAM, 0, broker)) error = errno;
    struct sigaction stop_signal = {.sa_handler = interrupt}, child_signal = {.sa_handler = SIG_DFL};
    if (!error && (sigaction(SIGINT, &stop_signal, NULL) || sigaction(SIGTERM, &stop_signal, NULL) ||
                   sigaction(SIGCHLD, &child_signal, NULL))) error = errno;
    if (!error && (control = instance_control_socket(path, 1)) < 0) error = errno;
    Member members[MEMBER_LIMIT] = {0};
    uint64_t next_checkpoint_collection = 0;
    while (!error && !interrupted && stop < 0) {
        struct pollfd pollers[] = {{control, POLLIN, 0}, {broker[0], POLLIN, 0}};
        if (poll(pollers, 2, 20) < 0 && errno != EINTR) { error = errno; break; }
        instance_jobs_reap(&jobs);
        if (pollers[1].revents & POLLIN) rootfs_serve(&root, broker[0], &local, &jobs);
        if (pollers[0].revents & POLLIN)
            request_member(control, worker, &root, broker[1], members, &stop, &jobs, &local, wl_sock && *wl_sock);
        for (size_t i = 0; i < MEMBER_LIMIT; ++i) reap_finished(&members[i], &jobs, &local);
        if (local.checkpoints) {
            uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            if (now >= next_checkpoint_collection) {
                local_checkpoint_collect(&local);
                next_checkpoint_collection = now + UINT64_C(1000000000);
            }
        }
    }
    if (control >= 0) close(control);
    terminate_members(members, &local);
    instance_jobs_destroy(&jobs);
    if (control >= 0) unlink(path);
    if (broker[0] >= 0) close(broker[0]);
    if (broker[1] >= 0) close(broker[1]);
    if (local_ready) local_namespace_destroy(&local);
    rootfs_destroy(&root);
    vmia_dns_stop(dns);
    reply_and_close(stop, error, 0);
    return error ? failure("serve instance", error) : 0;
}

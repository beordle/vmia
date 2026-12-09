// What macOS does for the command line (core/instance/launch.h; refactor/31-cli.md, section 4).
//
// `vmia` is one executable that is also every worker of its instances (instance_role): run as the
// command, it maps the RunSpec onto an instance, a supervisor process over the guest's host
// directories (instance.h, instance_service.h), and asks it for the first member, giving it the
// start record (worker_start.h) that the worker runs from. The AArch64 worker is the copy of this
// executable in ELFRuntimeWorker.app beside it, signed into the App Sandbox; the x86-64 build,
// which Rosetta runs, is its own worker.
//
// An instance with a name answers at STATE_DIR/run/NAME (host/posix/control.h) from a thread of
// this process: `stop`, `exec`, `snapshot` of its first process (the worker's checkpoint gate,
// process.h), and the simulated camera.

#include "checkpoint_channel.h"
#include "instance.h"
#include "process.h"
#include "rootfs.h"
#include "serial.h"
#include "worker_start.h"
#include "host/posix/control.h"
#include "host/posix/detach.h"
#include "host/posix/postcopy_tcp.h"
#include "host/posix/snapshot_lazy.h"
#include "core/snapshot/http_source.h"
#include "core/snapshot/snapshot.h"

#include "host/posix/errno_map.h"
#include "core/instance/control.h"
#include "core/instance/launch.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <termios.h>
#include <unistd.h>

extern char **environ;

static int fail(const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    fputs("vmia: ", stderr);
    vfprintf(stderr, format, arguments);
    fputc('\n', stderr);
    va_end(arguments);
    return INSTANCE_FAILED;
}

// ---- The executable's roles -----------------------------------------------------------------------

int instance_role(int argc, char **argv) {
    if (argc != 2 || strcmp(argv[1], WORKER_ROLE)) return -1;
    // Only a supervisor starts a worker (process.c), with its start record.
    char *bytes = NULL;
    WorkerStart start;
    int error = fcntl(WORKER_START_FD, F_GETFD) < 0 ? EBADF : worker_start_read(WORKER_START_FD, &bytes, &start);
    if (error) {
        fprintf(stderr, "vmia: %s is for the workers an instance starts (%s)\n", WORKER_ROLE, strerror(error));
        return INSTANCE_FAILED;
    }
    close(WORKER_START_FD);
    int status = darwin_worker_main(&start);
    worker_start_free(&start);
    free(bytes);
    return status;
}

// The worker of this executable's instances: the copy in its sandboxed bundle beside it, or, for the
// x86-64 build, this executable itself. 0, or a host errno.
static int worker_path(char worker[PATH_MAX], int unsandboxed) {
    char executable[PATH_MAX], resolved[PATH_MAX];
    uint32_t capacity = sizeof(executable);
    if (_NSGetExecutablePath(executable, &capacity)) return ENAMETOOLONG;
    if (!realpath(executable, resolved)) return errno;
#if defined(__x86_64__)
    (void)unsandboxed;
    memcpy(worker, resolved, strlen(resolved) + 1);
    return 0;
#else
    if (unsandboxed) {
        memcpy(worker, resolved, strlen(resolved) + 1);
        return 0;
    }
    *strrchr(resolved, '/') = '\0';
    int length = snprintf(worker, PATH_MAX, "%s/ELFRuntimeWorker.app/Contents/MacOS/ELFRuntimeWorker", resolved);
    if (length < 0 || length >= PATH_MAX) return ENAMETOOLONG;
    return access(worker, X_OK) ? errno : 0;
#endif
}

// ---- Snapshots of the first process -----------------------------------------------------------------
//
// The first process of an instance with a name has the gate and the stream (process.h), where the
// worker takes snapshots (instance_host.snapshot). The worker freezes the guest when it reads
// CHECKPOINT_SAVE (or CHECKPOINT_SAVE_SAME_CPU) on its gate, sends the image through the stream
// (checkpoint_channel.h), takes this side's status of it, and says CHECKPOINT_READY on the gate; then
// CHECKPOINT_COMMIT ends it, CHECKPOINT_ABORT lets it go on. A snapshot it cannot take ends the
// stream with CHECKPOINT_STREAM_CANCEL and why: the process is not one a snapshot holds (core says
// which: another process in the instance, a program at fixed addresses, ...), and goes on. The control thread asks and
// carries the image to the client (take); the thread that waits for the member answers READY
// (publish), once the client has said whether the instance ends (resume).

typedef struct {
    int gate;   // this side of the gate
    int stream; // this side of the image stream
    pthread_mutex_t lock;
    pthread_cond_t decided;
    int pending;  // an image went to the client, and the worker waits for the answer
    int decision; // 0 while pending; 1: end, 2: go on
} Checkpoint;

static int take_snapshot(void *host, int same_cpu,
                         int (*emit)(void *context, const void *data, size_t size), void *context, char *message,
                         size_t capacity) {
    Checkpoint *checkpoint = host;
    if (!checkpoint) {
        snprintf(message, capacity, "this vmia's worker takes no snapshots");
        return -LINUX_ENOTSUP;
    }
    const char save = same_cpu ? CHECKPOINT_SAVE_SAME_CPU : CHECKPOINT_SAVE;
    if (checkpoint_channel_send(checkpoint->gate, &save, 1)) {
        snprintf(message, capacity, "the instance's first process has ended");
        return -LINUX_ESRCH;
    }
    static unsigned char buffer[1 << 16];
    int error = 0, emitted = 0;
    uint32_t length;
    for (;;) {
        if (checkpoint_channel_read(checkpoint->stream, &length, sizeof(length))) return -LINUX_EPIPE;
        if (!length || length == CHECKPOINT_STREAM_CANCEL) break;
        while (length) {
            size_t count = length < sizeof(buffer) ? length : sizeof(buffer);
            if (checkpoint_channel_read(checkpoint->stream, buffer, count)) return -LINUX_EPIPE;
            // A client that went away gets no more; the image is still read to its end.
            if (!error) error = emit(context, buffer, count);
            emitted = 1;
            length -= (uint32_t)count;
        }
    }
    if (length == CHECKPOINT_STREAM_CANCEL) {
        char why[CHECKPOINT_REASON_MAX + 1] = "";
        uint32_t size;
        if (checkpoint_channel_read(checkpoint->stream, &size, sizeof(size)) || size > CHECKPOINT_REASON_MAX ||
            checkpoint_channel_read(checkpoint->stream, why, size))
            return -LINUX_EPIPE;
        why[size] = 0;
        snprintf(message, capacity, "%s", why);
        return -LINUX_EAGAIN;
    }
    const uint32_t status = error || !emitted ? EIO : 0;
    if (status) {
        checkpoint_channel_send(checkpoint->stream, &status, sizeof(status));
        snprintf(message, capacity, "the snapshot did not reach the client");
        return error ? error : -LINUX_EIO;
    }
    pthread_mutex_lock(&checkpoint->lock);
    checkpoint->pending = 1;
    checkpoint->decision = 0;
    pthread_mutex_unlock(&checkpoint->lock);
    if (checkpoint_channel_send(checkpoint->stream, &status, sizeof(status))) return -LINUX_EPIPE;
    return 0;
}

static void resume_snapshot(void *host, int end) {
    Checkpoint *checkpoint = host;
    if (!checkpoint) return;
    pthread_mutex_lock(&checkpoint->lock);
    if (checkpoint->pending) {
        checkpoint->decision = end ? 1 : 2;
        pthread_cond_broadcast(&checkpoint->decided);
    }
    pthread_mutex_unlock(&checkpoint->lock);
}

// The worker's READY: 0 to end it (the client has the snapshot whole), else it goes on.
static int publish_snapshot(void *context) {
    Checkpoint *checkpoint = context;
    pthread_mutex_lock(&checkpoint->lock);
    while (checkpoint->pending && !checkpoint->decision) pthread_cond_wait(&checkpoint->decided, &checkpoint->lock);
    int end = checkpoint->pending && checkpoint->decision == 1;
    checkpoint->pending = 0;
    pthread_mutex_unlock(&checkpoint->lock);
    return end ? 0 : 1;
}

// ---- A member's start record ------------------------------------------------------------------------

static int is_http_url(const char *s) {
    return s && (!strncmp(s, "http://", 7) || !strncmp(s, "https://", 8));
}

static int is_remote_restore_url(const char *s) {
    return is_http_url(s) || (s && !strncmp(s, "tcp://", 6));
}

// The start record (worker_start.h) of a member of the instance `spec` starts, into *record and
// *size: its program `argv`, environment `env` and identity `user`, or the snapshot's process
// (`restore`); the rest, the instance's. The `first` member publishes the instance's ports. 0, E2BIG
// or ENOMEM.
static int member_record_ex(const RunSpec *spec, RunStrings argv, RunStrings env, const char *cwd, const char *user,
                            bool first, bool restore, bool ready, uint32_t restore_member, uint32_t restore_member_count,
                            uint32_t restore_member_pid, char **record, size_t *size) {
    char *remap = NULL;
    if (restore && run_spec_remap(spec, &remap)) return ENOMEM;
    WorkerStart start = {.argv = argv, .env = env, .cwd = cwd, .user = user, .restore = restore,
                         .restore_lazy = restore && spec->restore_lazy,
                         .restore_url = (restore && is_remote_restore_url(spec->restore)) ? spec->restore : NULL,
                         .root_url = (spec->root_kind == RUN_ROOT_PACK && is_http_url(spec->root.host)) ? spec->root.host : NULL,
                         .restore_member = restore_member,
                         .restore_member_count = restore_member_count,
                         .restore_member_pid = restore_member_pid,
                         .remap = remap, .ready = ready};
    worker_start_of_instance(spec, &start);
    if (first) start.publish = spec->publish;
    int error = worker_start_encode(&start, record, size);
    free(remap);
    return !error ? 0 : error == -LINUX_E2BIG ? E2BIG : ENOMEM;
}

static int member_record(const RunSpec *spec, RunStrings argv, RunStrings env, const char *cwd, const char *user,
                         bool first, bool restore, bool ready, char **record, size_t *size) {
    return member_record_ex(spec, argv, env, cwd, user, first, restore, ready, 0, 0, 0, record, size);
}

static unsigned probe_restore_members(const RunSpec *spec, int image_fd,
                                      uint32_t member_pids[SNAPSHOT_SESSION_LIMIT]) {
    if (!spec->restore) return 1;
    SnapshotSessionSource *sess = calloc(1, sizeof(*sess));
    if (!sess) return 1;
    unsigned members = 1;
    if (image_fd >= 0) {
        PosixSnapshotFileSource fsrc;
        SnapshotSource src;
        if (!posix_snapshot_source_file_init(&src, &fsrc, image_fd) &&
            snapshot_session_read_source(&src, sess) == 1 && sess->session.members > 1) {
            members = sess->session.members;
            for (unsigned i = 0; i < members && i < SNAPSHOT_SESSION_LIMIT; ++i)
                member_pids[i] = sess->member_span[i].pid;
        }
    } else if (spec->restore && !strncmp(spec->restore, "tcp://", 6)) {
        SnapshotPostCopySource *pc = calloc(1, sizeof(*pc));
        SnapshotSource src;
        if (pc && !posix_postcopy_connect_tcp(spec->restore, &src, pc, NULL, 0)) {
            if (snapshot_session_read_source(&src, sess) == 1 && sess->session.members > 1) {
                members = sess->session.members;
                for (unsigned i = 0; i < members && i < SNAPSHOT_SESSION_LIMIT; ++i)
                    member_pids[i] = sess->member_span[i].pid;
            }
            snapshot_postcopy_client_destroy(pc);
        }
        free(pc);
    } else if (is_http_url(spec->restore)) {
        SnapshotHttpSource *hsrc = calloc(1, sizeof(*hsrc));
        SnapshotSource src;
        int allow_http = strncmp(spec->restore, "http://", 7) == 0;
        if (hsrc && !snapshot_source_http_init(&src, hsrc, NULL, spec->restore, allow_http)) {
            if (snapshot_session_read_source(&src, sess) == 1 && sess->session.members > 1) {
                members = sess->session.members;
                for (unsigned i = 0; i < members && i < SNAPSHOT_SESSION_LIMIT; ++i)
                    member_pids[i] = sess->member_span[i].pid;
            }
            snapshot_source_http_destroy(hsrc);
        }
        free(hsrc);
    }
    snapshot_session_source_release(sess);
    free(sess);
    return members;
}

typedef struct {
    const char *control;
    char *record;
    size_t size;
    int streams[3];
    InstanceCheckpoint checkpoint;
} RestorePeerArg;

static void *run_restore_peer(void *opaque) {
    RestorePeerArg *arg = opaque;
    int32_t status = 0;
    (void)instance_member(arg->control, arg->record, arg->size, arg->streams, &arg->checkpoint, -1, &status);
    free(arg->record);
    free(arg);
    return NULL;
}

// ---- The control channel of an instance with a name -------------------------------------------------

typedef struct {
    PosixControlName name;
    int wake[2]; // written when the instance has ended: the thread returns
    const RunSpec *spec;    // the run's: what an exec'd process has of the instance's settings
    const char *supervisor; // the instance's control socket (instance.h)
    Checkpoint *checkpoint; // the first process's snapshots; NULL where the worker takes none
    pthread_t thread;
    // The exec'd processes still running, each waited for by a thread of its own (exec_command).
    pthread_mutex_t lock;
    pthread_cond_t idle;
    size_t execs;
} Channel;

static void stop_instance(void *host) {
    const Channel *channel = host;
    instance_stop(channel->supervisor);
}

static int other_command(void *host, const char *command, char *message, size_t capacity) {
    const Channel *channel = host;
    int attach = !strcmp(command, "camera-attach");
    if (!attach && strcmp(command, "camera-detach")) {
        snprintf(message, capacity, "unknown command %.200s: this instance takes camera-attach and camera-detach", command);
        return -LINUX_EINVAL;
    }
    if (instance_camera(channel->supervisor, attach)) {
        snprintf(message, capacity, "the instance's camera did not change");
        return -LINUX_EIO;
    }
    return 0;
}

static int take(void *host, int same_cpu, int (*emit)(void *, const void *, size_t), void *context, char *message,
                size_t capacity) {
    return take_snapshot(((const Channel *)host)->checkpoint, same_cpu, emit, context, message, capacity);
}

static void resume(void *host, int end) { resume_snapshot(((const Channel *)host)->checkpoint, end); }

// One exec'd process: its thread starts it as a member of the instance, waits for it to end, and
// answers the client.
typedef struct {
    Channel *channel;
    int client;
    int streams[3];
    char *record;
    size_t size;
} Exec;

static void *run_exec(void *opaque) {
    Exec *exec = opaque;
    Channel *channel = exec->channel;
    int32_t status = 0;
    // A process that cannot start its program says why on the client's standard error, as the
    // first one does; a worker that cannot start at all is said on the run's, and ends with 125.
    if (instance_member(channel->supervisor, exec->record, exec->size, exec->streams, NULL, -1, &status))
        status = INSTANCE_FAILED << 8;
    ControlStream stream = posix_control_stream(&exec->client);
    (void)kernel_control_exited(&stream, status); // a client that went away leaves the process be
    close(exec->client);
    for (int fd = 0; fd < 3; ++fd) close(exec->streams[fd]);
    free(exec->record);
    free(exec);
    pthread_mutex_lock(&channel->lock);
    if (!--channel->execs) pthread_cond_broadcast(&channel->idle);
    pthread_mutex_unlock(&channel->lock);
    return NULL;
}

// exec (ControlHost.exec): one more member of the instance, a guest process with no parent there
// and a session of its own, started from the request's program, environment and identity and the
// run's other settings (member_record).
static int exec_command(void *host, const ControlStream *stream, char *message, size_t capacity) {
    Channel *channel = host;
    Exec *exec = calloc(1, sizeof(*exec));
    if (!exec) return -LINUX_ENOMEM;
    *exec = (Exec){.channel = channel, .client = -1, .streams = {-1, -1, -1}};
    void *request = NULL;
    size_t size = 0;
    ControlExec asked = {0};
    int decoded = 0;
    int error = posix_control_take_request(*(const int *)stream->stream, &request, &size, exec->streams);
    if (error) {
        snprintf(message, capacity, "cannot read the request (%d)", error);
        goto fail;
    }
    if ((error = kernel_control_exec_decode(request, size, &asked))) {
        snprintf(message, capacity, "the request is not one");
        goto fail;
    }
    decoded = 1;
    const RunStrings argv = {(const char **)asked.argv, asked.argc}, env = {(const char **)asked.env, asked.envc};
    error = member_record(channel->spec, argv, env, asked.cwd, asked.user ? asked.user : channel->spec->user, false, false,
                          false, &exec->record, &exec->size);
    if (error) {
        snprintf(message, capacity, "%s", error == E2BIG ? "the arguments and environment are too long" : "out of memory");
        error = error == E2BIG ? -LINUX_E2BIG : -LINUX_ENOMEM;
        goto fail;
    }
    if ((exec->client = fcntl(*(const int *)stream->stream, F_DUPFD_CLOEXEC, 0)) < 0) {
        snprintf(message, capacity, "cannot keep the client: %s", strerror(errno));
        error = -LINUX_EMFILE;
        goto fail;
    }
    pthread_mutex_lock(&channel->lock);
    ++channel->execs;
    pthread_mutex_unlock(&channel->lock);
    pthread_t thread;
    if ((error = pthread_create(&thread, NULL, run_exec, exec))) {
        pthread_mutex_lock(&channel->lock);
        --channel->execs;
        pthread_mutex_unlock(&channel->lock);
        snprintf(message, capacity, "cannot start the process: %s", strerror(error));
        error = -LINUX_EAGAIN;
        goto fail;
    }
    pthread_detach(thread);
    kernel_control_exec_free(&asked);
    free(request);
    return 0;

fail:
    if (decoded) kernel_control_exec_free(&asked);
    free(request);
    if (exec->client >= 0) close(exec->client);
    for (int fd = 0; fd < 3; ++fd)
        if (exec->streams[fd] >= 0) close(exec->streams[fd]);
    free(exec->record);
    free(exec);
    return error;
}

// Answers the clients one after the other, until the instance has ended.
static void *serve_channel(void *opaque) {
    Channel *channel = opaque;
    const ControlHost host = {.take = take, .resume = resume, .stop = stop_instance, .other = other_command,
                              .exec = exec_command, .host = channel};
    for (;;) {
        struct pollfd waits[] = {{channel->name.listener, POLLIN, 0}, {channel->wake[0], POLLIN, 0}};
        if (poll(waits, 2, -1) < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (waits[1].revents) break;
        int client = accept(channel->name.listener, NULL, NULL);
        if (client < 0) continue;
        fcntl(client, F_SETFD, FD_CLOEXEC);
        int enabled = 1;
        setsockopt(client, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
        ControlStream stream = posix_control_stream(&client);
        kernel_control_serve(&stream, &host);
        close(client);
    }
    return NULL;
}

// ---- The caller's terminal ---------------------------------------------------------------------------
//
// The supervisor starts each worker in a process group of its own (process.c), which the caller's
// terminal does not let read: a guest that read it would stop (SIGTTIN). Where a standard stream is
// a terminal, the member gets one end of a pseudo-terminal of its own instead, and this process
// carries the bytes between the other end and its own streams, with its terminal raw while it reads
// it, and passes the terminal's size on as it changes, as `docker run -t` does.

typedef struct {
    int master, slave;
    int input;     // STDIN_FILENO while its bytes go to the guest, else -1
    int output[2]; // where the guest's bytes go: this process's descriptors 1 and 2
    int wake[2];   // the member has ended
    struct termios saved;
    int raw;
    pthread_t thread;
} Terminal;

static int resized[2] = {-1, -1}; // SIGWINCH's self-pipe

static void on_resize(int signal) {
    (void)signal;
    int saved = errno;
    (void)!write(resized[1], "", 1);
    errno = saved;
}

static void write_all(int fd, const unsigned char *bytes, size_t size) {
    while (size) {
        ssize_t count = write(fd, bytes, size);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return;
        bytes += count;
        size -= (size_t)count;
    }
}

static void *carry_terminal(void *opaque) {
    Terminal *terminal = opaque;
    unsigned char buffer[1 << 14];
    int ending = 0;
    for (;;) {
        struct pollfd waits[] = {
            {terminal->master, POLLIN, 0},
            {terminal->input, POLLIN, 0},
            {resized[0], POLLIN, 0},
            {terminal->wake[0], POLLIN, 0},
        };
        // Once the member ended, what the guest wrote last is still read, without waiting.
        int ready = poll(waits, ending ? 1 : 4, ending ? 0 : -1);
        if (ready < 0 && errno == EINTR) continue;
        if (ready <= 0) break;
        if (waits[0].revents) {
            ssize_t count = read(terminal->master, buffer, sizeof(buffer));
            if (count <= 0 && !(count < 0 && errno == EINTR)) break; // EIO: nothing holds the guest's end
            if (count > 0) write_all(terminal->output[0], buffer, (size_t)count);
        }
        if (ending) continue;
        if (waits[1].revents) {
            ssize_t count = read(terminal->input, buffer, sizeof(buffer));
            if (count > 0) write_all(terminal->master, buffer, (size_t)count);
            else if (!(count < 0 && errno == EINTR)) terminal->input = -1;
        }
        if (waits[2].revents) {
            char drained[16];
            (void)!read(resized[0], drained, sizeof(drained));
            struct winsize size;
            if (!ioctl(terminal->output[0], TIOCGWINSZ, &size) || !ioctl(STDIN_FILENO, TIOCGWINSZ, &size))
                ioctl(terminal->master, TIOCSWINSZ, &size);
        }
        if (waits[3].revents) ending = 1;
    }
    return NULL;
}

// A pseudo-terminal of `size`: terminal->master and terminal->slave. 0, or a host errno.
static int open_terminal(Terminal *terminal, const struct winsize *size) {
    char name[128];
    int master = posix_openpt(O_RDWR | O_NOCTTY), slave = -1;
    int error = master < 0 || fcntl(master, F_SETFD, FD_CLOEXEC) || grantpt(master) || unlockpt(master) ||
                        ptsname_r(master, name, sizeof(name))
                    ? errno : 0;
    if (!error && (slave = open(name, O_RDWR | O_NOCTTY | O_CLOEXEC)) < 0) error = errno;
    if (error) {
        if (master >= 0) close(master);
        return error;
    }
    ioctl(master, TIOCSWINSZ, size);
    terminal->master = master;
    terminal->slave = slave;
    return 0;
}

// The member's streams into `streams`: this process's own, a closed one as /dev/null, a terminal as
// the guest's end of `terminal` (terminal->master -1 when none is). 0, or a host errno.
static int terminal_start(Terminal *terminal, int streams[3]) {
    *terminal = (Terminal){.master = -1, .slave = -1, .input = -1, .output = {STDOUT_FILENO, STDERR_FILENO},
                           .wake = {-1, -1}};
    int any = 0;
    for (int fd = STDIN_FILENO; fd <= STDERR_FILENO; ++fd) {
        streams[fd] = fd;
        if (fcntl(fd, F_GETFD) < 0) {
            int null = open("/dev/null", O_RDWR | O_CLOEXEC);
            if (null < 0) return errno;
            // Kept open in its slot: the slot stays taken, and the process ends soon.
            if (null != fd) {
                streams[fd] = null;
            }
        } else if (isatty(fd)) {
            any = 1;
        }
    }
    if (!any) return 0;
    struct winsize size = {.ws_row = 24, .ws_col = 80};
    for (int fd = STDIN_FILENO; fd <= STDERR_FILENO; ++fd)
        if (isatty(fd) && !ioctl(fd, TIOCGWINSZ, &size)) break;
    int error = open_terminal(terminal, &size);
    if (error) return error;
    for (int fd = STDIN_FILENO; fd <= STDERR_FILENO; ++fd)
        if (isatty(fd)) streams[fd] = terminal->slave;
    if (isatty(STDIN_FILENO)) {
        terminal->input = STDIN_FILENO;
        if (!tcgetattr(STDIN_FILENO, &terminal->saved)) {
            struct termios raw = terminal->saved;
            cfmakeraw(&raw);
            terminal->raw = !tcsetattr(STDIN_FILENO, TCSANOW, &raw);
        }
    }
    // The guest's bytes go where its first terminal stream went.
    terminal->output[0] = isatty(STDOUT_FILENO) ? STDOUT_FILENO : STDERR_FILENO;
    if (resized[0] < 0 && !pipe(resized)) {
        for (int i = 0; i < 2; ++i) fcntl(resized[i], F_SETFD, FD_CLOEXEC);
        fcntl(resized[1], F_SETFL, O_NONBLOCK);
        struct sigaction action = {.sa_handler = on_resize};
        sigemptyset(&action.sa_mask);
        sigaction(SIGWINCH, &action, NULL);
    }
    error = pipe(terminal->wake) ? errno : pthread_create(&terminal->thread, NULL, carry_terminal, terminal);
    if (error) {
        if (terminal->raw) tcsetattr(STDIN_FILENO, TCSANOW, &terminal->saved);
        close(terminal->master);
        close(terminal->slave);
        terminal->master = terminal->slave = -1;
    }
    return error;
}

// Once the member ended: its last bytes, and this process's terminal as it was.
static void terminal_end(Terminal *terminal) {
    if (terminal->master < 0) return;
    close(terminal->slave);
    (void)!write(terminal->wake[1], "", 1);
    pthread_join(terminal->thread, NULL);
    if (terminal->raw) tcsetattr(STDIN_FILENO, TCSANOW, &terminal->saved);
    close(terminal->master);
    close(terminal->wake[0]);
    close(terminal->wake[1]);
}

// ---- vmia run, vmia restore -------------------------------------------------------------------------

// Whether macOS can start `spec` beyond what instance_host says. NULL, or why not.
static const char *unsupported(const RunSpec *spec) {
    if (spec->restore && spec->argv.count) return "a restore takes no program";
    return NULL;
}

// The start record of the first process.
static int start_record(const RunSpec *spec, char **record, size_t *size) {
    RunStrings environment = {0};
    if (!spec->restore && run_spec_environment(spec, environ, &environment)) return ENOMEM;
    int error = member_record(spec, spec->argv, environment, spec->cwd, spec->user, true, spec->restore != NULL, spec->detach,
                              record, size);
    free(environment.items);
    return error;
}

int instance_run(const RunSpec *spec) {
    const char *refused = unsupported(spec);
    if (refused) return fail("%s", refused);
    // -d: the instance is the child's; this process waits until its first worker says it runs
    // (host/posix/detach.h, WORKER_READY_FD).
    int detached;
    if (spec->detach) {
        int ran = posix_detach(spec, &detached);
        if (ran) return ran < 0 ? INSTANCE_FAILED : detached;
    }
    char message[256];
    RootfsConfig rootfs;
    if (rootfs_config_from_spec(spec, &rootfs, message, sizeof(message))) return fail("%s", message);
    static HostSerialConfig serial;
    for (size_t i = 0; i < spec->serial_count; ++i) {
        int error = darwin_serial_authorize(&serial, spec->serials[i].host, spec->serials[i].guest);
        if (error) return fail("--serial %s:%s: %s", spec->serials[i].host, spec->serials[i].guest, strerror(error));
    }
    const InstanceSettings settings = {.egress = spec->egress, .serial = &serial};
    int unsandboxed = strcmp(run_spec_sandbox(spec, &instance_host), "none") == 0;
    for (size_t di = 0; di < spec->debug.count && !unsandboxed; ++di)
        if (strcmp(spec->debug.items[di], "engine=hv") == 0) unsandboxed = 1;
    char worker[PATH_MAX];
    int error = worker_path(worker, unsandboxed);
    if (error) return fail("cannot find the worker beside vmia: %s", strerror(error));
    char *record;
    size_t size;
    if ((error = start_record(spec, &record, &size)))
        return fail("%s", error == E2BIG ? "the arguments and environment are too long" : "out of memory");

    int status = INSTANCE_FAILED;
    int image = -1, gate[2] = {-1, -1}, stream[2] = {-1, -1};
    Checkpoint checkpoint = {.gate = -1, .stream = -1, .lock = PTHREAD_MUTEX_INITIALIZER,
                             .decided = PTHREAD_COND_INITIALIZER};
    const WorkerCheckpointPublisher publisher = {.publish = publish_snapshot, .context = &checkpoint};
    InstanceCheckpoint member = {.restore = -1, .stream = -1, .worker_gate = -1, .launcher_gate = -1};
    Channel channel = {.name = {.listener = -1, .directory = -1}, .wake = {-1, -1}, .spec = spec,
                       .lock = PTHREAD_MUTEX_INITIALIZER, .idle = PTHREAD_COND_INITIALIZER};
    int serving = 0;
    PrivateInstance own = {.supervisor = -1};

    unsigned restore_members = 1;
    uint32_t restore_member_pids[SNAPSHOT_SESSION_LIMIT] = {0};
    if (spec->restore && !is_remote_restore_url(spec->restore)) {
        if ((image = open(spec->restore, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) < 0) {
            fail("cannot open the snapshot %s: %s", spec->restore, strerror(errno));
            goto done;
        }
        member.restore = image;
        restore_members = probe_restore_members(spec, image, restore_member_pids);
    } else if (spec->restore && is_remote_restore_url(spec->restore)) {
        member.restore_remote = 1;
        restore_members = probe_restore_members(spec, -1, restore_member_pids);
    }
    if (restore_members > 1) {
        free(record);
        record = NULL;
        size = 0;
        RunStrings no_env = {0};
        if ((error = member_record_ex(spec, spec->argv, no_env, spec->cwd, spec->user, true, true, spec->detach,
                                      0, restore_members, restore_member_pids[0], &record, &size))) {
            fail("cannot encode session restore record");
            goto done;
        }
    }
    if (spec->name && instance_host.snapshot) {
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, gate) || socketpair(AF_UNIX, SOCK_STREAM, 0, stream)) {
            fail("cannot make the checkpoint channel: %s", strerror(errno));
            goto done;
        }
        for (int i = 0; i < 2; ++i) {
            fcntl(gate[i], F_SETFD, FD_CLOEXEC);
            fcntl(stream[i], F_SETFD, FD_CLOEXEC);
        }
        int enabled = 1;
        setsockopt(gate[0], SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
        setsockopt(stream[0], SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
        checkpoint.gate = gate[0];
        checkpoint.stream = stream[0];
        member.stream = stream[1];
        member.worker_gate = gate[1];
        member.launcher_gate = gate[0];
        member.publisher = &publisher;
        channel.checkpoint = &checkpoint;
    }
    if (spec->name && posix_control_listen(spec->state_dir, spec->name, &channel.name, message, sizeof(message))) {
        fail("%s", message);
        goto done;
    }
    if ((error = instance_private_start(&own, worker, &rootfs, &settings))) {
        fail("cannot start the instance: %s", strerror(error));
        goto done;
    }
    if (spec->name) {
        channel.supervisor = own.control;
        if (pipe(channel.wake) || (error = pthread_create(&channel.thread, NULL, serve_channel, &channel))) {
            fail("cannot answer as %s: %s", spec->name, strerror(errno));
            goto done;
        }
        serving = 1;
    }
    Terminal terminal;
    int streams[3];
    if ((error = terminal_start(&terminal, streams))) {
        fail("cannot give the guest a terminal: %s", strerror(error));
        goto done;
    }
    pthread_t peer_threads[SNAPSHOT_SESSION_LIMIT];
    unsigned peer_thread_count = 0;
    if (restore_members > 1) {
        RunStrings no_env = {0};
        for (unsigned i = 1; i < restore_members; ++i) {
            RestorePeerArg *arg = calloc(1, sizeof(*arg));
            if (!arg) continue;
            if (member_record_ex(spec, spec->argv, no_env, spec->cwd, spec->user, false, true, false,
                                 i, restore_members, restore_member_pids[i], &arg->record, &arg->size)) {
                free(arg);
                continue;
            }
            arg->control = own.control;
            for (int s = 0; s < 3; ++s) arg->streams[s] = streams[s];
            arg->checkpoint = (InstanceCheckpoint){
                .restore = member.restore, .restore_remote = member.restore_remote,
                .stream = -1, .worker_gate = -1, .launcher_gate = -1,
            };
            if (!pthread_create(&peer_threads[peer_thread_count], NULL, run_restore_peer, arg)) {
                ++peer_thread_count;
            } else {
                free(arg->record);
                free(arg);
            }
        }
    }
    int32_t ended;
    status = instance_member(own.control, record, size, streams, spec->restore || channel.checkpoint ? &member : NULL,
                             posix_detach_end(), &ended);
    if (!status) status = kernel_control_shell_status(ended);
    for (unsigned i = 0; i < peer_thread_count; ++i) pthread_join(peer_threads[i], NULL);
    terminal_end(&terminal);

done:
    if (serving) {
        (void)!write(channel.wake[1], "", 1);
        pthread_join(channel.thread, NULL);
    }
    instance_private_stop(&own);
    // The instance has ended, and with it every exec'd process: their threads answer their clients.
    pthread_mutex_lock(&channel.lock);
    while (channel.execs) pthread_cond_wait(&channel.idle, &channel.lock);
    pthread_mutex_unlock(&channel.lock);
    posix_control_release(&channel.name);
    const int fds[] = {image, gate[0], gate[1], stream[0], stream[1], channel.wake[0], channel.wake[1]};
    for (size_t i = 0; i < sizeof(fds) / sizeof(fds[0]); ++i)
        if (fds[i] >= 0) close(fds[i]);
    free(record);
    return status;
}

// ---- The other commands -------------------------------------------------------------------------
//
// vmia exec, vmia ps, vmia stop and vmia snapshot are host/posix/launch_client.c's.

// The host's serial ports, which --serial gives an instance.
int instance_list_devices(void) {
    int error = darwin_serial_list();
    return error ? fail("cannot list the serial ports: %s", strerror(error)) : 0;
}

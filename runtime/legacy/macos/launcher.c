#include "instance.h"
#include "process.h"
#include "rootfs.h"
#include "session.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int failed(const char *operation, int error) {
    fprintf(stderr, "elfrun: %s: %s\n", operation, strerror(error));
    return 125;
}

static int worker_path(char worker[PATH_MAX]) {
    char executable[PATH_MAX], resolved[PATH_MAX];
    uint32_t capacity = sizeof(executable);
    if (_NSGetExecutablePath(executable, &capacity)) return ENAMETOOLONG;
    if (!realpath(executable, resolved)) return errno;
    *strrchr(resolved, '/') = '\0';
    int length = snprintf(worker, PATH_MAX, "%s/ELFRuntimeWorker.app/Contents/MacOS/ELFRuntimeWorker", resolved);
    return length < 0 || length >= PATH_MAX ? ENAMETOOLONG : 0;
}

typedef struct {
    DarwinSession *state;
    int descriptor;
    const char *temporary, *destination;
} SessionLaunch;

static volatile sig_atomic_t freeze_requested;

static void request_freeze(int sig) {
    (void)sig;
    freeze_requested = 1;
}

static int run_standalone(const char *worker, const char *rootfs, char *argv[], unsigned options, int checkpoint,
                          const SessionLaunch *session) {
    int streams[3] = {-1, -1, -1};
    for (int fd = 0; fd < 3; ++fd) {
        if (fcntl(fd, F_GETFD) >= 0) streams[fd] = fd;
        else if (errno != EBADF) return failed("check standard descriptor", errno);
    }
    Rootfs root;
    if (rootfs_init(&root, rootfs, NULL, 0, NULL)) return failed("open guest backing storage", errno);
    int mount = -1;
    int input = rootfs ? rootfs_open(&root, argv[1], &mount) : open(argv[1], O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (input < 0) {
        int error = errno;
        rootfs_destroy(&root);
        return failed("open ELF", error);
    }
    int channel[2] = {-1, -1};
    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, channel)) {
        int error = errno;
        close(input);
        rootfs_destroy(&root);
        return failed("open guest broker channel", error);
    }
    argv[0] = (char *)worker;
    pid_t child;
    int pack = options & WORKER_AOT_EXPORT ? -1 : worker_open_aot_pack();
    int error = worker_spawn(&child, worker, argv, input, mount, channel[1], -1, pack,
                             worker_perf_channel(), checkpoint, session ? session->descriptor : -1, streams, options, NULL);
    if (pack >= 0) close(pack);
    close(input);
    close(channel[1]);
    int status, checkpoint_error = 0;
    const char *operation = "launch sandboxed worker";
    while (!error) {
        pid_t finished = waitpid(child, &status, WNOHANG);
        if (finished == child) {
            if (session) darwin_session_kill(session->state);
            break;
        }
        if (finished < 0) {
            if (errno == EINTR) continue;
            error = errno;
            operation = "wait for sandboxed worker";
            break;
        }
        struct pollfd ready = {.fd = channel[0], .events = POLLIN};
        if (poll(&ready, 1, 20) > 0 && (ready.revents & POLLIN)) rootfs_serve(&root, channel[0], NULL, NULL);
        if (session) {
            int result = darwin_session_service(session->state, checkpoint, session->temporary,
                                                session->destination, freeze_requested);
            if (result && !checkpoint_error) {
                checkpoint_error = result;
                fprintf(stderr, "elfrun: session checkpoint: %s\n", strerror(result));
            }
        }
    }
    close(channel[0]);
    rootfs_destroy(&root);
    if (error) return failed(operation, error);
    return checkpoint_error ? 125 : worker_exit_status(status);
}

static int run_checkpoint(const char *worker, const char *path, char **argv, int saving) {
    char temporary[PATH_MAX];
    int fd;
    if (saving) {
        int count = snprintf(temporary, sizeof(temporary), "%s.tmp.XXXXXX", path);
        if (count < 0 || (size_t)count >= sizeof(temporary)) return failed("checkpoint path", ENAMETOOLONG);
        fd = mkstemp(temporary);
    } else {
        fd = open(path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    }
    if (fd < 0) return failed("open checkpoint", errno);
    if (saving && fchmod(fd, S_IRUSR | S_IWUSR)) {
        int error = errno;
        close(fd);
        unlink(temporary);
        return failed("protect checkpoint", error);
    }
    unsigned options = saving ? WORKER_CHECKPOINT_SAVE : WORKER_CHECKPOINT_RESTORE;
    int result = run_standalone(worker, NULL, argv, options, fd, NULL);
    if (saving && !result) {
        off_t length = lseek(fd, 0, SEEK_END);
        if (length == 0) result = failed("guest exited before saving a checkpoint", EINVAL);
        else if (length < 0 || fsync(fd) || link(temporary, path)) result = failed("publish checkpoint", errno);
    }
    close(fd);
    if (saving) unlink(temporary);
    return result;
}

static int run_session(const char *worker, const char *root, const char *path, char **argv, int saving, unsigned options) {
    char temporary[PATH_MAX];
    int fd;
    if (saving) {
        int size = snprintf(temporary, sizeof(temporary), "%s.tmp.XXXXXX", path);
        if (size < 0 || (size_t)size >= sizeof(temporary)) return failed("checkpoint path", ENAMETOOLONG);
        fd = mkstemp(temporary);
    } else fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return failed("open session checkpoint", errno);
    char control_path[] = "/tmp/vmia-darwin-session.XXXXXX";
    int control = mkstemp(control_path), error = 0;
    if (control < 0) error = errno;
    else unlink(control_path);
    SessionLaunch launch = {.descriptor = control, .temporary = saving ? temporary : NULL, .destination = path};
    if (!error) error = darwin_session_control_create(control, &launch.state);
    if (!error && saving) {
        struct sigaction action = {.sa_handler = request_freeze};
        sigemptyset(&action.sa_mask);
        if (sigaction(SIGUSR2, &action, NULL)) error = errno;
    }
    int result = error ? failed("initialize session checkpoint", error) :
        run_standalone(worker, root, argv, options | WORKER_FIXED_NATIVE | (saving ? WORKER_SESSION_SAVE : WORKER_SESSION_RESTORE),
                       fd, &launch);
    if (saving && !result && !darwin_session_saved(launch.state)) result = failed("session snapshot was not published", EINVAL);
    if (launch.state) darwin_session_control_destroy(launch.state);
    if (control >= 0) close(control);
    close(fd);
    if (saving) unlink(temporary);
    return result;
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "instance-stop")) return instance_stop(argv[2]);
    if (argc >= 5 && !strcmp(argv[1], "run")) {
        if (!strcmp(argv[2], "--instance")) return instance_run(argv[3], argv + 4, 0);
        if (!strcmp(argv[2], "--instance-tty")) return instance_run(argv[3], argv + 4, 1);
    }
    char worker[PATH_MAX];
    int error = worker_path(worker);
    if (error) return failed("resolve worker path", error);
    if (argc == 5 && !strcmp(argv[1], "instance") && !strcmp(argv[2], "--rootfs"))
        return instance_serve(worker, argv[3], NULL, argv[4]);
    if (argc == 7 && !strcmp(argv[1], "instance") && !strcmp(argv[2], "--rootfs") && !strcmp(argv[4], "--home"))
        return instance_serve(worker, argv[3], argv[5], argv[6]);
    if (argc >= 8 && (!strcmp(argv[1], "checkpoint") || !strcmp(argv[1], "restore")) && !strcmp(argv[2], "--session")) {
        int saving = !strcmp(argv[1], "checkpoint"), i = 3;
        unsigned options = 0;
        char guest_env[WORKER_GUEST_ENV_BYTES] = "";
        size_t env_used = 0;
        for (; i < argc; ++i) {
            if (!saving && !strcmp(argv[i], "--eager") && !(options & WORKER_SESSION_EAGER)) options |= WORKER_SESSION_EAGER;
            else if (!saving && !strcmp(argv[i], "--pager-stats") && !(options & WORKER_SESSION_PAGER_STATS))
                options |= WORKER_SESSION_PAGER_STATS;
            else if (saving && !strcmp(argv[i], "--env") && i + 1 < argc) {
                const char *entry = argv[++i];
                const char *equals = strchr(entry, '=');
                size_t length = strlen(entry);
                if (!equals || equals == entry || strchr(entry, '\n') || length + 2 > sizeof(guest_env) - env_used)
                    return failed("invalid guest environment", EINVAL);
                memcpy(guest_env + env_used, entry, length);
                env_used += length;
                guest_env[env_used++] = '\n';
                guest_env[env_used] = 0;
            }
            else break;
        }
        if (argc >= i + 5 && !env_used && !strcmp(argv[i], "--rootfs") && !strcmp(argv[i + 3], "--"))
            return run_session(worker, argv[i + 1], argv[i + 2], argv + i + 3, saving, options);
        if (argc >= i + 5 && !strcmp(argv[i], "--instance") && !strcmp(argv[i + 3], "--"))
            return instance_run_session(argv[i + 1], argv[i + 2], argv + i + 4, saving, options, guest_env);
    }
    if (argc >= 5 && !strcmp(argv[1], "checkpoint") && !strcmp(argv[3], "--"))
        return run_checkpoint(worker, argv[2], argv + 3, 1);
    if (argc == 5 && !strcmp(argv[1], "restore") && !strcmp(argv[3], "--"))
        return run_checkpoint(worker, argv[2], argv + 3, 0);
    int offline = argc >= 2 && !strcmp(argv[1], "aot-pack");
    if (argc >= 3 && (offline || !strcmp(argv[1], "run"))) {
        unsigned options = worker_options() | (offline ? WORKER_AOT_EXPORT | WORKER_FIXED_AOT : 0);
        if (argc >= 5 && !strcmp(argv[2], "--rootfs") && (!offline || argc == 5))
            return run_standalone(worker, argv[3], argv + 3, options, -1, NULL);
        if (strcmp(argv[2], "--rootfs") && strcmp(argv[2], "--instance") && (!offline || argc == 3))
            return run_standalone(worker, NULL, argv + 1, options, -1, NULL);
    }
    fputs("usage: elfrun run [--rootfs DIRECTORY | --instance CONTROL] ELF [ARG...]\n"
          "       elfrun aot-pack [--rootfs DIRECTORY] ELF > PACKAGE\n"
          "       elfrun checkpoint SNAPSHOT -- STATIC_PIE [ARG...]\n"
          "       elfrun restore SNAPSHOT -- STATIC_PIE\n"
          "       elfrun checkpoint --session --rootfs ROOT SNAPSHOT -- ELF [ARG...]\n"
          "       elfrun restore --session [--eager] [--pager-stats] --rootfs ROOT SNAPSHOT -- ELF\n"
          "       elfrun checkpoint|restore --session --instance CONTROL SNAPSHOT -- ELF [ARG...]\n"
          "       elfrun instance --rootfs DIRECTORY [--home DIRECTORY] CONTROL\n"
          "       elfrun instance-stop CONTROL\n", stderr);
    return 2;
}

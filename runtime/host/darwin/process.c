#include "process.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

unsigned worker_options(void) {
    const char *watch = getenv("ELFRUN_CODE_WRITE_WATCH");
    return (getenv("ELFRUN_TRACE") ? WORKER_TRACE : 0) |
           (getenv("ELFRUN_SYSCALL_STATS") ? WORKER_SYSCALL_STATS : 0) |
           (watch && !strcmp(watch, "0") ? WORKER_NO_WRITE_WATCH : 0);
}

int worker_exit_status(int status) {
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return WIFSIGNALED(status) ? 128 + WTERMSIG(status) : 125;
}

int worker_checkpoint_answer(int channel, const WorkerCheckpointPublisher *publisher) {
    char request;
    ssize_t count;
    do { count = recv(channel, &request, 1, MSG_DONTWAIT); } while (count < 0 && errno == EINTR);
    if (count < 0) return errno == EAGAIN ? 0 : errno;
    if (!count) return EPIPE;
    if (request != CHECKPOINT_READY) return EPROTO;
    char answer = publisher->publish(publisher->context) ? CHECKPOINT_ABORT : CHECKPOINT_COMMIT;
    do { count = send(channel, &answer, 1, MSG_NOSIGNAL); } while (count < 0 && errno == EINTR);
    return count == 1 ? 0 : count < 0 ? errno : EIO;
}

static char pending_cache_tmp[1024];
static char pending_cache_dst[1024];

static void commit_pending_cache(void) {
    if (!pending_cache_tmp[0] || !pending_cache_dst[0]) return;
    struct stat st;
    int valid = 0;
    if (stat(pending_cache_tmp, &st) == 0 && st.st_size >= 216) {
        int fd = open(pending_cache_tmp, O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            uint64_t magic = 0, total_bytes = 0;
            if (pread(fd, &magic, sizeof(magic), 0) == (ssize_t)sizeof(magic) &&
                pread(fd, &total_bytes, sizeof(total_bytes), 208) == (ssize_t)sizeof(total_bytes) &&
                magic == UINT64_C(0x3143545861696d76) && total_bytes == (uint64_t)st.st_size) {
                valid = 1;
            }
            close(fd);
        }
    }
    if (valid) rename(pending_cache_tmp, pending_cache_dst);
    else unlink(pending_cache_tmp);
    pending_cache_tmp[0] = 0;
}

int worker_spawn(pid_t *pid, const char *worker, char *const argv[], int broker, int lifetime,
                 int checkpoint, int checkpoint_control, const int streams[3], unsigned options) {
    posix_spawnattr_t attributes;
    posix_spawn_file_actions_t actions;
    int error = posix_spawnattr_init(&attributes);
    if (error) return error;
    error = posix_spawn_file_actions_init(&actions);
    if (error) {
        posix_spawnattr_destroy(&attributes);
        return error;
    }
    sigset_t mask, defaults;
    sigemptyset(&mask);
    sigfillset(&defaults);
    short flags = POSIX_SPAWN_CLOEXEC_DEFAULT | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETPGROUP;
    if (!(error = posix_spawnattr_setsigmask(&attributes, &mask)))
        error = posix_spawnattr_setsigdefault(&attributes, &defaults);
    if (!error) error = posix_spawnattr_setpgroup(&attributes, 0);
    if (!error) error = posix_spawnattr_setflags(&attributes, flags);
    int cache_read_fd = -1, cache_write_fd = -1;
    const char *cache_dir = getenv("ELFRUN_CACHE_DIR");
    if (cache_dir && *cache_dir && strcmp(cache_dir, "0")) {
        mkdir(cache_dir, 0700);
        char dst[1024], tmp[1024];
        if (snprintf(dst, sizeof(dst), "%s/aarch64-darwin.tc", cache_dir) < (int)sizeof(dst) &&
            snprintf(tmp, sizeof(tmp), "%s/aarch64-darwin.tc.tmp.%ld", cache_dir, (long)getpid()) < (int)sizeof(tmp)) {
            cache_read_fd = open(dst, O_RDONLY | O_CLOEXEC);
            cache_write_fd = open(tmp, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
            if (cache_write_fd >= 0 && !pending_cache_tmp[0]) {
                snprintf(pending_cache_tmp, sizeof(pending_cache_tmp), "%s", tmp);
                snprintf(pending_cache_dst, sizeof(pending_cache_dst), "%s", dst);
                atexit(commit_pending_cache);
            }
        }
    }
    const int sources[WORKER_FIRST_FREE_FD] = {streams[0], streams[1], streams[2], broker, lifetime,
                                              checkpoint, checkpoint_control, cache_read_fd, cache_write_fd};
    int copies[WORKER_FIRST_FREE_FD];
    for (int fd = 0; fd < WORKER_FIRST_FREE_FD; ++fd) copies[fd] = -1;
    for (int target = 0; !error && target < WORKER_FIRST_FREE_FD; ++target) {
        if (sources[target] < 0) continue;
        int copy = fcntl(sources[target], F_DUPFD_CLOEXEC, WORKER_FIRST_FREE_FD);
        if (copy < 0) error = errno;
        else {
            copies[target] = copy;
            error = posix_spawn_file_actions_adddup2(&actions, copy, target);
        }
    }
    char *environment[32], trace_environment[128], user_environment[64];
    size_t envc = 0;
    // The guest's identity (refactor/15-credentials.md), as the worker's start-up reads it.
    const char *user = getenv("ELFRUN_USER");
    if (options & WORKER_DARWIN_INIT) {
        environment[envc++] = "ELFRUN_USER=0:0";
        environment[envc++] = "ELFRUN_DARWIN_INIT=1";
    } else if (user && *user && strlen(user) < sizeof(user_environment) - sizeof("ELFRUN_USER=")) {
        snprintf(user_environment, sizeof(user_environment), "ELFRUN_USER=%s", user);
        environment[envc++] = user_environment;
    }
    const char *allow_setuid = getenv("ELFRUN_ALLOW_SETUID");
    if (allow_setuid && !strcmp(allow_setuid, "1")) environment[envc++] = "ELFRUN_ALLOW_SETUID=1";
    if (options & WORKER_TRACE) {
        const char *tv = getenv("ELFRUN_TRACE");
        snprintf(trace_environment, sizeof(trace_environment), "ELFRUN_TRACE=%s", (tv && *tv) ? tv : "1");
        environment[envc++] = trace_environment;
    }
    if (options & WORKER_SYSCALL_STATS) environment[envc++] = "ELFRUN_SYSCALL_STATS=1";
    if (options & WORKER_NO_WRITE_WATCH) environment[envc++] = "ELFRUN_CODE_WRITE_WATCH=0";
    // The instance's network, the engines' settings (engine/shadow/x86_64.h, arch/x86_64/), and the
    // guest window the AArch64 worker keeps the guest's memory in (worker/darwin_aarch64.c).
    const char *const settings[] = {"ELFRUN_EGRESS", "ELFRUN_DNS", "VMIA_PROXY", "ELFRUN_SECCOMP_TRACE",
                                    "ELFRUN_GDB", "ELFRUN_TRACE_PROC", "ELFRUN_OSLOG_STDERR",
                                    "ELFRUN_INSN_POLICY", "ELFRUN_CPU", "ELFRUN_SHADOW_BANKS", "ELFRUN_SHADOW_TRACE",
                                    "ELFRUN_SHADOW_CHECKED", "ELFRUN_SHADOW_FAULTS", "ELFRUN_SHADOW_SHARE",
                                    "ELFRUN_CACHE_DIR", "ELFRUN_WINDOW",
                                    "ELFRUN_WINDOW_SIZE", "ELFRUN_WINDOW_ARENA", "ELFRUN_WINDOW_SHIFT",
                                    "ELFRUN_WINDOW_FORK"};
    char *host_settings[sizeof(settings) / sizeof(settings[0])] = {0};
    for (size_t i = 0; !error && i < sizeof(settings) / sizeof(settings[0]); ++i) {
        const char *value = getenv(settings[i]);
        if (!value) continue;
        if (asprintf(&host_settings[i], "%s=%s", settings[i], value) < 0) {
            error = ENOMEM;
            break;
        }
        environment[envc++] = host_settings[i];
    }
    environment[envc] = NULL;
    if (!error) error = posix_spawn(pid, worker, &actions, &attributes, argv, environment);
    for (size_t i = 0; i < sizeof(host_settings) / sizeof(host_settings[0]); ++i) {
        char *value = host_settings[i];
        for (volatile char *byte = value; byte && *byte; ++byte) *byte = 0;
        free(value);
    }
    if (cache_read_fd >= 0) close(cache_read_fd);
    if (cache_write_fd >= 0) close(cache_write_fd);
    for (int i = 0; i < WORKER_FIRST_FREE_FD; ++i)
        if (copies[i] >= 0) close(copies[i]);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attributes);
    return error;
}

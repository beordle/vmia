#include "process.h"
#include "slice.h"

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

int worker_spawn(pid_t *pid, const char *worker, int broker, int lifetime, int start, int restore, int checkpoint,
                 int checkpoint_control, int ready, const int streams[3]) {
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
    // The worker is this slice of the universal vmia, under Rosetta too (slice.h).
    if (!error) error = darwin_spawn_slice(&attributes, DARWIN_SLICE_SELF);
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
                                              checkpoint, checkpoint_control, start, ready, restore,
                                              cache_read_fd, cache_write_fd};
    int copies[WORKER_FIRST_FREE_FD];
    for (int fd = 0; fd < WORKER_FIRST_FREE_FD; ++fd) copies[fd] = -1;
    for (int target = 0; !error && target < WORKER_FIRST_FREE_FD; ++target) {
        if (sources[target] < 0) {
            // A guest daemon may close a standard stream before spawning another worker.
            // Keep host descriptors 0..2 reserved so a later tmpfs backing file cannot
            // become libc's stdin, stdout or stderr in the new host process.
            if (target < 3)
                error = posix_spawn_file_actions_addopen(&actions, target, "/dev/null",
                                                         target ? O_WRONLY : O_RDONLY, 0);
            continue;
        }
        int copy = fcntl(sources[target], F_DUPFD_CLOEXEC, WORKER_FIRST_FREE_FD);
        if (copy < 0) error = errno;
        else {
            copies[target] = copy;
            error = posix_spawn_file_actions_adddup2(&actions, copy, target);
        }
    }
    // Everything the worker runs with is in its start record; only optional Darwin/diagnostic flags pass through.
    char *argv[] = {(char *)worker, WORKER_ROLE, NULL};
    char *environment[12];
    char trace_env[256];
    char oslog_env[256];
    size_t envc = 0;
    // Forked guest workers (e.g. launchd -> WindowServer) may initialize the host Metal.framework
    // virtual GPU backend after fork() without exec(); set before libobjc's _objc_init() runs.
    environment[envc++] = "OBJC_DISABLE_INITIALIZE_FORK_SAFETY=YES";
    if (getenv("ELFRUN_GRAPHICS")) environment[envc++] = "ELFRUN_GRAPHICS=1";
    if (getenv("ELFRUN_UNSANDBOXED")) environment[envc++] = "ELFRUN_UNSANDBOXED=1";
    if (cache_read_fd >= 0) environment[envc++] = "ELFRUN_SHADOW_CACHE_READ=1";
    if (cache_write_fd >= 0) environment[envc++] = "ELFRUN_SHADOW_CACHE_WRITE=1";
    const char *trace_proc = getenv("ELFRUN_TRACE_PROC");
    if (trace_proc && *trace_proc && snprintf(trace_env, sizeof(trace_env), "ELFRUN_TRACE_PROC=%s", trace_proc) < (int)sizeof(trace_env))
        environment[envc++] = trace_env;
    const char *oslog = getenv("ELFRUN_OSLOG_STDERR");
    if (oslog && *oslog && snprintf(oslog_env, sizeof(oslog_env), "ELFRUN_OSLOG_STDERR=%s", oslog) < (int)sizeof(oslog_env))
        environment[envc++] = oslog_env;
    environment[envc] = NULL;
    if (!error) error = posix_spawn(pid, worker, &actions, &attributes, argv, environment);
    if (cache_read_fd >= 0) close(cache_read_fd);
    if (cache_write_fd >= 0) close(cache_write_fd);
    for (int i = 0; i < WORKER_FIRST_FREE_FD; ++i)
        if (copies[i] >= 0) close(copies[i]);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attributes);
    return error;
}

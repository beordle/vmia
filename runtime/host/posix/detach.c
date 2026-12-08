// -d on a POSIX host (detach.h), and the host's random bytes (core/instance/launch.h).

#include "detach.h"
#include "core/instance/launch.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/random.h>
#include <sys/wait.h>
#include <unistd.h>

// The child's end of the pipe its parent waits on; -1 once the child said it is ready, or in a
// process that did not detach.
static int ready_end = -1;

int instance_random(void *buffer, size_t size) {
    // getentropy gives at most 256 bytes a call.
    for (size_t done = 0; done < size;) {
        size_t part = size - done < 256 ? size - done : 256;
        if (getentropy((unsigned char *)buffer + done, part)) return -1;
        done += part;
    }
    return 0;
}

// The child of posix_detach goes on from the parent's command line, name chosen.
const char *instance_detached_name(void) { return NULL; }

static int cloexec_pipe(int ends[2]) {
    if (pipe(ends)) return -1;
    if (fcntl(ends[0], F_SETFD, FD_CLOEXEC) || fcntl(ends[1], F_SETFD, FD_CLOEXEC)) {
        close(ends[0]);
        close(ends[1]);
        return -1;
    }
    return 0;
}

// What the child wrote to the log, to the caller's standard error.
static void show_log(int log) {
    char buffer[4096];
    off_t at = 0;
    for (;;) {
        ssize_t count = pread(log, buffer, sizeof(buffer), at);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) break;
        at += count;
        for (ssize_t written = 0; written < count;) {
            ssize_t step = write(STDERR_FILENO, buffer + written, (size_t)(count - written));
            if (step < 0 && errno == EINTR) continue;
            if (step <= 0) return;
            written += step;
        }
    }
}

int posix_detach(const RunSpec *spec, int *status) {
    int log = open(spec->log, O_RDWR | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (log < 0) {
        fprintf(stderr, "vmia: -d: cannot open %s: %s\n", spec->log, strerror(errno));
        return -1;
    }
    int empty = open("/dev/null", O_RDONLY | O_CLOEXEC);
    int ends[2] = {-1, -1};
    if (empty < 0 || cloexec_pipe(ends)) {
        fprintf(stderr, "vmia: -d: %s\n", strerror(errno));
        if (empty >= 0) close(empty);
        close(log);
        return -1;
    }
    fflush(stdout);
    fflush(stderr);
    pid_t child = fork();
    if (child < 0) {
        fprintf(stderr, "vmia: -d: cannot start the instance's process: %s\n", strerror(errno));
        close(ends[0]);
        close(ends[1]);
        close(empty);
        close(log);
        return -1;
    }
    if (!child) {
        close(ends[0]);
        // Away from the caller's terminal: its hangup and its keys' signals are not the instance's.
        setsid();
        if (dup2(empty, STDIN_FILENO) < 0 || dup2(log, STDOUT_FILENO) < 0 || dup2(log, STDERR_FILENO) < 0) _exit(INSTANCE_FAILED);
        close(empty);
        close(log);
        ready_end = ends[1];
        return 0;
    }
    close(ends[1]);
    close(empty);
    char byte;
    ssize_t count;
    do count = read(ends[0], &byte, 1);
    while (count < 0 && errno == EINTR);
    close(ends[0]);
    if (count == 1) {
        // The child goes on; nothing here waits for it (it is not this process's to reap: when this
        // process ends, it is init's).
        close(log);
        printf("%s\n", spec->name);
        *status = 0;
        return 1;
    }
    // The child ended, or every process that held its end did, before it was ready.
    int waited;
    while (waitpid(child, &waited, 0) < 0 && errno == EINTR) {}
    show_log(log);
    close(log);
    *status = WIFEXITED(waited) ? WEXITSTATUS(waited) : WIFSIGNALED(waited) ? 128 + WTERMSIG(waited) : INSTANCE_FAILED;
    if (!*status) *status = INSTANCE_FAILED;
    return 1;
}

int posix_detach_end(void) { return ready_end; }

void posix_detach_ready(void) {
    if (ready_end < 0) return;
    static const char ready = 1;
    while (write(ready_end, &ready, 1) < 0 && errno == EINTR) {}
    close(ready_end);
    ready_end = -1;
}

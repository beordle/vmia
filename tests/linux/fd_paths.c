/* The names /proc/PID/fd gives an open file: the path it was opened by, as Linux's d_path makes it,
   for a file of a file mount (/etc/hosts, /etc/hostname, /etc/resolv.conf, which the worker
   generates), of /proc (/proc/self/status by the process's pid) and /sys, and of the root, read through /proc/self/fd and through
   /proc/PARENT/fd by a child. Wine finds the Unix path of a handle so (server/fd.c reads
   /proc/self/fd/N), and other programs print it.

   Usage: fd_paths. A path that cannot be opened is said and skipped: the native kernel is its
   oracle, and run.sh runs it under the worker with the same root. Self-checking. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static const char *const paths[] = {
    "/etc/hosts", "/etc/hostname", "/etc/resolv.conf", "/proc/version", "/sys/devices/system/cpu/online", "/dev/null",
};
enum { PATHS = sizeof(paths) / sizeof(paths[0]) };

// The link /proc/PID/fd/FD names: whether it is `want`.
static int names(pid_t pid, int fd, const char *want, const char *who) {
    char link[64], target[4096];
    snprintf(link, sizeof(link), "/proc/%d/fd/%d", (int)pid, fd);
    ssize_t length = readlink(link, target, sizeof(target) - 1);
    if (length < 0) return printf("%s: readlink %s: %s\n", who, link, strerror(errno)), 0;
    target[length] = 0;
    if (strcmp(target, want)) return printf("%s: %s names \"%s\", not %s\n", who, link, target, want), 0;
    return 1;
}

int main(int argc, char **argv) {
    (void)argc;
    setvbuf(stdout, NULL, _IONBF, 0);
    int fds[PATHS + 2];
    const char *wanted[PATHS + 2];
    char self[4096], own_status[64];
    if (!realpath(argv[0], self)) return perror("realpath"), 1;
    // /proc/self is the process's own directory: the file is named by its pid.
    snprintf(own_status, sizeof(own_status), "/proc/%d/status", (int)getpid());
    int count = 0, ok = 1;
    for (int i = 0; i <= PATHS + 1; ++i) {
        const char *path = i < PATHS ? paths[i] : i == PATHS ? self : "/proc/self/status";
        int fd = open(path, O_RDONLY);
        if (fd < 0) {
            printf("%s: skipped (%s)\n", path, strerror(errno));
            continue;
        }
        fds[count] = fd;
        wanted[count++] = i == PATHS + 1 ? own_status : path;
    }
    for (int i = 0; i < count; ++i) ok &= names(getpid(), fds[i], wanted[i], "self");
    pid_t parent = getpid(), child = fork();
    if (child == 0) {
        int good = 1;
        for (int i = 0; i < count; ++i) good &= names(parent, fds[i], wanted[i], "child");
        _exit(good ? 0 : 1);
    }
    int status;
    if (child < 0 || waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status)) ok = 0;
    if (!ok) return 1;
    printf("fd_paths ok (%d files)\n", count);
    return 0;
}

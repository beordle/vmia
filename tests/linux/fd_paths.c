/* The names /proc/PID/fd gives an open file: the path it was opened by, as Linux's d_path makes it,
   for a file of a file mount (/etc/hosts, /etc/hostname, /etc/resolv.conf, which the worker
   generates), of /proc (a file of /proc/self by the process's pid: its text files, oom_score_adj,
   uid_map, gid_map, setgroups, fdinfo/N, and those of a thread's directory) and /sys, and of the
   root, read through /proc/self/fd and through /proc/PARENT/fd by a child. Wine finds the Unix path
   of a handle so (server/fd.c reads /proc/self/fd/N), and other programs print it.

   Usage: fd_paths [--skippable PATH...]. A path that cannot be opened is said and skipped; with
   --skippable, only the PATHs given (as this list spells them) may be: run.sh gives those the native
   run skipped, the native kernel being its oracle, when it runs it under the worker with the same
   root. Self-checking. */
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
    "/proc/self/status", "/proc/self/oom_score_adj", "/proc/self/uid_map", "/proc/self/gid_map",
    "/proc/self/setgroups", "/proc/self/fdinfo/0", "/proc/self/task/TID/status", "/proc/self/task/TID/fdinfo/0",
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

// `path` with TID for the process's own id (its first thread's), and the name Linux gives it:
// /proc/self is the process's own directory, so a file there is named by its pid.
static void name_of(const char *path, char *opened, char *want, size_t size) {
    char pid[16];
    snprintf(pid, sizeof(pid), "%d", (int)getpid());
    const char *tid = strstr(path, "TID");
    if (tid) snprintf(opened, size, "%.*s%s%s", (int)(tid - path), path, pid, tid + 3);
    else snprintf(opened, size, "%s", path);
    if (!strncmp(opened, "/proc/self/", 11)) snprintf(want, size, "/proc/%s/%s", pid, opened + 11);
    else if (!realpath(opened, want)) snprintf(want, size, "%s", opened);
}

// Whether `path` may fail to open: any may without --skippable, else those it names.
static int skippable(const char *path, int argc, char **argv) {
    if (argc < 2 || strcmp(argv[1], "--skippable")) return 1;
    for (int i = 2; i < argc; ++i)
        if (!strcmp(argv[i], path)) return 1;
    return 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    int fds[PATHS + 1];
    static char wanted[PATHS + 1][4096];
    char self[4096], opened[4096];
    if (!realpath(argv[0], self)) return perror("realpath"), 1;
    int count = 0, ok = 1;
    for (int i = 0; i <= PATHS; ++i) {
        name_of(i < PATHS ? paths[i] : self, opened, wanted[count], sizeof(opened));
        int fd = open(opened, O_RDONLY);
        const char *path = i < PATHS ? paths[i] : self;
        if (fd < 0 && !skippable(path, argc, argv)) {
            printf("%s: cannot open %s (%s), which the native run opened\n", path, opened, strerror(errno));
            ok = 0;
        }
        if (fd < 0) {
            printf("%s: skipped (%s)\n", path, strerror(errno));
            continue;
        }
        fds[count++] = fd;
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

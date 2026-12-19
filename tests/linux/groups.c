// Guest program for tests/linux/run.sh: supplementary groups up to Linux's NGROUPS_MAX (65536)
// (runtime/refactor/15-credentials.md, section 27). Built as a static musl x86-64 executable; run
// as root, natively first (the oracle) and then under vmia. Prints "ok NAME" or "FAIL NAME: ..."
// and, when all pass, PASSED.
//
//   groups run DIR     as root: setgroups of 1000 and of 65536 groups, read back by getgroups and
//                      /proc/self/status (sorted, as Linux keeps them) and by a thread; EINVAL at
//                      65537 and for a getgroups buffer too small; a fork child and an exec of this
//                      program keep them; a user (setuid 1000) reads a file of DIR (which must
//                      exist) by its group, the last of the 65536, and not by one it lacks; then
//                      back to 3 groups and to none
//   groups check N     (exec'd by run) the groups are N of the pattern run set

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

enum { MAX = 65536, BASE = 100000 };

static int failures;

static void report(const char *name, int ok, const char *detail) {
    if (ok) printf("ok %s\n", name);
    else {
        printf("FAIL %s: %s (errno %d)\n", name, detail, errno);
        ++failures;
    }
    fflush(stdout);
}

// The i-th group of a list of n: given in falling order, so that reading them back sorted shows
// that the kernel sorted them.
static gid_t group_at(int n, int i) { return (gid_t)(BASE + 3 * (n - 1 - i)); }

static gid_t *pattern(int n) {
    gid_t *list = malloc((size_t)n * sizeof(*list));
    for (int i = 0; list && i < n; ++i) list[i] = group_at(n, i);
    return list;
}

// getgroups gives the n groups, sorted.
static int getgroups_are(int n) {
    if (getgroups(0, NULL) != n) return 0;
    gid_t *back = malloc((size_t)(n ? n : 1) * sizeof(*back));
    int ok = back && getgroups(n, back) == n;
    for (int i = 0; ok && i < n; ++i) ok = back[i] == (gid_t)(BASE + 3 * i);
    free(back);
    return ok;
}

// /proc/self/status's Groups: line has the n groups, sorted, each followed by a space.
static int status_groups_are(int n) {
    int fd = open("/proc/self/status", O_RDONLY);
    if (fd < 0) return 0;
    size_t capacity = 1 << 22, length = 0;
    char *text = malloc(capacity);
    ssize_t got;
    while (text && (got = read(fd, text + length, capacity - 1 - length)) > 0) length += (size_t)got;
    close(fd);
    if (!text) return 0;
    text[length] = 0;
    char *line = strstr(text, "\nGroups:\t");
    int ok = line != NULL;
    char *at = ok ? line + 9 : NULL;
    for (int i = 0; ok && i < n; ++i) {
        char *end;
        unsigned long value = strtoul(at, &end, 10);
        ok = end != at && *end == ' ' && value == (unsigned long)(BASE + 3 * i);
        at = end + 1;
    }
    // Linux ends the line with a space even when there are none ("Groups:\t \n").
    if (ok) ok = n ? *at == '\n' : at[0] == ' ' && at[1] == '\n';
    free(text);
    return ok;
}

static int groups_are(int n) { return getgroups_are(n) && status_groups_are(n); }

static void *thread_reads(void *n) { return (void *)(intptr_t)getgroups_are((int)(intptr_t)n); }

static int in_thread(int n) {
    pthread_t thread;
    void *result = NULL;
    return !pthread_create(&thread, NULL, thread_reads, (void *)(intptr_t)n) && !pthread_join(thread, &result) &&
           result == (void *)1;
}

static int in_fork(int n) {
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) _exit(groups_are(n) && in_thread(n) ? 0 : 1);
    int status = 0;
    return pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static int in_exec(int n) {
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        char count[16];
        snprintf(count, sizeof(count), "%d", n);
        execl("/proc/self/exe", "groups", "check", count, (char *)NULL);
        _exit(127);
    }
    int status = 0;
    return pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

// As user 1000 with the groups it has, it reads `file` (group `gid`, mode 0040) and not `other`.
static int as_user_reads(const char *file, const char *other) {
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        if (setresuid(1000, 1000, 1000)) _exit(1);
        int fd = open(file, O_RDONLY);
        if (fd < 0) _exit(2);
        close(fd);
        errno = 0;
        if (open(other, O_RDONLY) >= 0 || errno != EACCES) _exit(3);
        _exit(0);
    }
    int status = 0;
    return pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static int make_file(const char *path, gid_t gid) {
    int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0040);
    if (fd < 0) return -1;
    close(fd);
    return chown(path, 0, gid) || chmod(path, 0040) ? -1 : 0;
}

// setgroups as the kernel takes it, whatever the C library does about the size.
static long set_groups(size_t n, const gid_t *list) { return syscall(SYS_setgroups, n, list); }

static int run(const char *dir) {
    gid_t *list = pattern(MAX + 1);
    if (!list) return 2;
    char file[512], other[512];
    snprintf(file, sizeof(file), "%s/by-group", dir);
    snprintf(other, sizeof(other), "%s/by-other", dir);
    report("groups-files", !make_file(file, group_at(MAX, 0)) && !make_file(other, BASE + 1), "making the files");

    gid_t *thousand = pattern(1000);
    report("groups-set-1000", thousand && !set_groups(1000, thousand), "setgroups(1000)");
    report("groups-get-1000", getgroups_are(1000), "getgroups after 1000");
    report("groups-status-1000", status_groups_are(1000), "/proc/self/status Groups after 1000");
    report("groups-thread-1000", in_thread(1000), "a thread's getgroups");
    report("groups-fork-1000", in_fork(1000), "a fork child's groups");
    report("groups-exec-1000", in_exec(1000), "an exec'd program's groups");
    gid_t small[4];
    errno = 0;
    report("groups-small-buffer", getgroups(4, small) == -1 && errno == EINVAL, "getgroups(4) of 1000");
    free(thousand);

    gid_t *all = pattern(MAX);
    report("groups-set-65536", all && !set_groups(MAX, all), "setgroups(65536)");
    report("groups-get-65536", getgroups_are(MAX), "getgroups after 65536");
    report("groups-status-65536", status_groups_are(MAX), "/proc/self/status Groups after 65536");
    report("groups-fork-65536", in_fork(MAX), "a fork child's groups");
    report("groups-exec-65536", in_exec(MAX), "an exec'd program's groups");
    report("groups-access", as_user_reads(file, other), "a user reading by its 65536th group");
    free(all);

    errno = 0;
    report("groups-65537", set_groups(MAX + 1, list) == -1 && errno == EINVAL, "setgroups(65537) is EINVAL");
    report("groups-65537-kept", getgroups_are(MAX), "a refused setgroups keeps the groups");
    errno = 0;
    report("groups-negative", set_groups((size_t)-1, list) == -1 && errno == EINVAL, "setgroups(-1) is EINVAL");

    gid_t *three = pattern(3);
    report("groups-set-3", three && !set_groups(3, three) && groups_are(3), "back to 3 groups");
    report("groups-fork-3", in_fork(3), "a fork child's 3 groups");
    free(three);
    report("groups-set-0", !set_groups(0, NULL) && groups_are(0), "back to none");
    free(list);
    unlink(file);
    unlink(other);
    if (!failures) printf("PASSED\n");
    return failures ? 1 : 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc == 3 && !strcmp(argv[1], "run")) return run(argv[2]);
    if (argc == 3 && !strcmp(argv[1], "check")) return groups_are(atoi(argv[2])) ? 0 : 1;
    fprintf(stderr, "usage: see tests/linux/groups.c\n");
    return 2;
}

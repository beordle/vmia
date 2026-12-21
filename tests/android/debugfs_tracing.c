// debugfs's "tracing" directory is tracefs, as Linux makes it (kernel/trace/trace.c,
// tracing_init_dentry: debugfs_create_automount("tracing", ...)): Android 10's libcutils opens only
// /sys/kernel/debug/tracing/trace_marker. On a debugfs of its own the test finds "tracing" in the
// top directory, a directory whose statfs says tracefs, trace_marker and trace in it, by path and
// relative to a descriptor of the directory, and a marker written there in trace. Needs root (it
// mounts debugfs on a directory of its own). With "strict" the mount must succeed, and the marker
// must also be in /sys/kernel/tracing/trace (vmia's: one ring per instance); without it a host that
// refuses the mount makes it say SKIPPED. Prints PASSED. On the host it writes to the machine's own
// trace buffer and puts tracing_on back as it found it.

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <unistd.h>

#define CHECK(cond)                                                                                         \
    do {                                                                                                    \
        if (!(cond)) {                                                                                      \
            fprintf(stderr, "line %d: %s (errno %d)\n", __LINE__, #cond, errno);                            \
            exit(1);                                                                                        \
        }                                                                                                   \
    } while (0)

static char dir[64];
static char was_on[8];

static char *slurp(const char *p) {
    static char text[1 << 20];
    int fd = open(p, O_RDONLY);
    if (fd < 0) return NULL;
    size_t length = 0;
    ssize_t n;
    while ((n = read(fd, text + length, sizeof(text) - 1 - length)) > 0) length += (size_t)n;
    close(fd);
    if (n < 0) return NULL;
    text[length] = 0;
    return text;
}

static long put(const char *p, const char *text) {
    int fd = open(p, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -errno;
    ssize_t n = write(fd, text, strlen(text));
    long result = n < 0 ? -errno : n;
    close(fd);
    return result;
}

static void restore(void) {
    char p[256];
    snprintf(p, sizeof(p), "%s/tracing/tracing_on", dir);
    if (*was_on) put(p, was_on);
}

int main(int argc, char **argv) {
    int strict = argc > 1 && !strcmp(argv[1], "strict");
    if (geteuid() != 0) {
        printf("SKIPPED: needs root\n");
        return 0;
    }
    snprintf(dir, sizeof(dir), "/tmp/vmia-debugfs-%d", (int)getpid());
    rmdir(dir); // what an earlier run that failed left (vmia's pids repeat)
    CHECK(mkdir(dir, 0755) == 0);
    if (mount("debugfs", dir, "debugfs", 0, NULL)) {
        int error = errno;
        CHECK(rmdir(dir) == 0);
        if (strict) {
            fprintf(stderr, "mount debugfs: %s\n", strerror(error));
            return 1;
        }
        printf("SKIPPED: the host refused to mount debugfs (%s)\n", strerror(error));
        return 0;
    }
    struct statfs fs;
    CHECK(statfs(dir, &fs) == 0 && fs.f_type == 0x64626720);

    // "tracing" is listed in debugfs's top directory, as a directory.
    DIR *top = opendir(dir);
    CHECK(top);
    int listed = 0;
    for (struct dirent *e; (e = readdir(top));)
        if (!strcmp(e->d_name, "tracing")) listed = e->d_type == DT_DIR || e->d_type == DT_UNKNOWN;
    closedir(top);
    CHECK(listed);

    char tracing[128], p[256];
    snprintf(tracing, sizeof(tracing), "%s/tracing", dir);
    struct stat st;
    CHECK(stat(tracing, &st) == 0 && S_ISDIR(st.st_mode));
    CHECK(statfs(tracing, &fs) == 0 && fs.f_type == 0x74726163);

    snprintf(p, sizeof(p), "%s/tracing_on", tracing);
    char *on = slurp(p);
    CHECK(on && (!strcmp(on, "1\n") || !strcmp(on, "0\n")));
    snprintf(was_on, sizeof(was_on), "%c", on[0]);
    atexit(restore);
    CHECK(put(p, "1") == 1);

    // trace_marker by path, as libcutils opens it.
    snprintf(p, sizeof(p), "%s/trace_marker", tracing);
    CHECK(stat(p, &st) == 0 && S_ISREG(st.st_mode));
    char one[64], two[64];
    snprintf(one, sizeof(one), "B|%d|vmia-debugfs-tracing", (int)getpid());
    snprintf(two, sizeof(two), "E|%d|vmia-debugfs-at", (int)getpid());
    CHECK(put(p, one) == (long)strlen(one));

    // /proc/self/fd names it by the path it was opened by (zygote keeps it open across a fork only
    // when that is on its list).
    int marker = open(p, O_WRONLY | O_CLOEXEC);
    CHECK(marker >= 0);
    char link[64], named[256];
    snprintf(link, sizeof(link), "/proc/self/fd/%d", marker);
    ssize_t n = readlink(link, named, sizeof(named) - 1);
    CHECK(n > 0);
    named[n] = 0;
    CHECK(!strcmp(named, p));
    close(marker);

    // And relative to a descriptor of the directory.
    int dfd = open(tracing, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(dfd >= 0);
    CHECK(fstatfs(dfd, &fs) == 0 && fs.f_type == 0x74726163);
    int fd = openat(dfd, "trace_marker", O_WRONLY | O_CLOEXEC);
    CHECK(fd >= 0);
    CHECK(write(fd, two, strlen(two)) == (ssize_t)strlen(two));
    close(fd);
    CHECK(fstatat(dfd, "trace", &st, 0) == 0 && S_ISREG(st.st_mode));
    snprintf(link, sizeof(link), "/proc/self/fd/%d", dfd);
    n = readlink(link, named, sizeof(named) - 1);
    CHECK(n > 0);
    named[n] = 0;
    CHECK(!strcmp(named, tracing));
    close(dfd);

    snprintf(p, sizeof(p), "%s/trace", tracing);
    char line[160];
    char *text = slurp(p);
    CHECK(text);
    snprintf(line, sizeof(line), "tracing_mark_write: %s\n", one);
    CHECK(strstr(text, line));
    snprintf(line, sizeof(line), "tracing_mark_write: %s\n", two);
    CHECK(strstr(text, line));

    // Nothing else is made in debugfs's top directory by it.
    snprintf(p, sizeof(p), "%s/tracing-not-there", dir);
    CHECK(stat(p, &st) < 0 && errno == ENOENT);

    if (strict) { // vmia's /sys/kernel/tracing is the same ring
        text = slurp("/sys/kernel/tracing/trace");
        CHECK(text && strstr(text, line));
    }
    restore();
    *was_on = 0;
    CHECK(umount2(dir, MNT_DETACH) == 0);
    CHECK(rmdir(dir) == 0);
    printf("PASSED\n");
    return 0;
}

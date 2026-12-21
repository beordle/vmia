// tracefs's trace_marker, trace and tracing_on, as Android's atrace (libcutils' trace-dev) uses
// them: it opens /sys/kernel/tracing/trace_marker (else /sys/kernel/debug/tracing/trace_marker)
// for writing and writes "B|PID|NAME" and "E|PID" to it. A write is one entry of trace, the text as
// written and a newline when it has none, "COMM-TID [CPU] FLAGS SECONDS.MICROS: tracing_mark_write:
// TEXT", after the nop tracer's header; a long write takes what one entry holds and says how much;
// while tracing_on is 0 a write is EBADF; opening trace with O_TRUNC empties it; trace_marker has
// no read (EINVAL); chmod changes the files' modes (init's "chmod 0222 .../trace_marker").
// Needs root (it mounts tracefs on a directory of its own). With "strict" the mount must succeed and
// /sys/kernel/tracing must have the files too (vmia's); without it a host that refuses the mount
// makes it say SKIPPED. Prints PASSED. On the host it writes to the machine's own trace buffer, and
// empties it, and puts tracing_on back as it found it.

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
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

static void path(char *out, const char *name) { snprintf(out, 256, "%s/%s", dir, name); }

// The whole of a file, or NULL.
static char *slurp(const char *name) {
    static char text[1 << 20];
    char p[256];
    path(p, name);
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

// A write of `text` (`length` bytes) to `name`: the bytes taken, or -errno.
static long put(const char *name, const void *text, size_t length) {
    char p[256];
    path(p, name);
    int fd = open(p, O_WRONLY);
    if (fd < 0) return -errno;
    ssize_t n = write(fd, text, length);
    long result = n < 0 ? -errno : n;
    close(fd);
    return result;
}

static long put_text(const char *name, const char *text) { return put(name, text, strlen(text)); }

static void restore(void) {
    if (*was_on) put_text("tracing_on", was_on);
}

static void finish(int unmount) {
    restore();
    if (unmount) CHECK(umount(dir) == 0);
    CHECK(rmdir(dir) == 0);
}

int main(int argc, char **argv) {
    int strict = argc > 1 && !strcmp(argv[1], "strict");
    if (geteuid() != 0) {
        printf("SKIPPED: needs root\n");
        return 0;
    }
    snprintf(dir, sizeof(dir), "/tmp/vmia-tracefs-%d", (int)getpid());
    CHECK(mkdir(dir, 0755) == 0);
    if (mount("tracefs", dir, "tracefs", 0, NULL)) {
        int error = errno;
        CHECK(rmdir(dir) == 0);
        if (strict) {
            fprintf(stderr, "mount tracefs: %s\n", strerror(error));
            return 1;
        }
        printf("SKIPPED: the host refused to mount tracefs (%s)\n", strerror(error));
        return 0;
    }
    struct statfs fs;
    CHECK(statfs(dir, &fs) == 0 && fs.f_type == 0x74726163);
    char *on = slurp("tracing_on");
    CHECK(on && (!strcmp(on, "1\n") || !strcmp(on, "0\n")));
    snprintf(was_on, sizeof(was_on), "%c", on[0]);
    atexit(restore);
    CHECK(put_text("tracing_on", "1") == 1);

    // The files' own modes; chmod changes them, as init's atrace.rc does.
    struct stat st;
    char p[256];
    path(p, "trace_marker");
    CHECK(stat(p, &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 07777) == 0220);
    CHECK(chmod(p, 0222) == 0 && stat(p, &st) == 0 && (st.st_mode & 07777) == 0222);
    CHECK(chmod(p, 0220) == 0);
    path(p, "trace");
    CHECK(stat(p, &st) == 0 && (st.st_mode & 07777) == 0640);
    path(p, "tracing_on");
    CHECK(stat(p, &st) == 0 && (st.st_mode & 07777) == 0640);

    // O_TRUNC empties the ring; the nop tracer's header.
    path(p, "trace");
    int fd = open(p, O_WRONLY | O_TRUNC);
    CHECK(fd >= 0);
    CHECK(write(fd, "x", 1) == 1); // taken, and nothing done
    close(fd);
    char *text = slurp("trace");
    CHECK(text && !strncmp(text, "# tracer: nop\n#\n# entries-in-buffer/entries-written: ", 53));
    CHECK(strstr(text, "#           TASK-PID     CPU#  |||||  TIMESTAMP  FUNCTION\n"));

    // Two entries, one without its newline; each says its writer's thread.
    char one[64], two[64], line[160];
    snprintf(one, sizeof(one), "B|%d|vmia-tracefs", (int)getpid());
    snprintf(two, sizeof(two), "E|%d\n", (int)getpid());
    CHECK(put_text("trace_marker", one) == (long)strlen(one));
    CHECK(put_text("trace_marker", two) == (long)strlen(two));
    text = slurp("trace");
    CHECK(text);
    char tid[16];
    snprintf(tid, sizeof(tid), "-%-7d [", (int)syscall(SYS_gettid));
    snprintf(line, sizeof(line), "tracing_mark_write: %s\n", one);
    char *at = strstr(text, line);
    CHECK(at);
    char *start = at;
    while (start > text && start[-1] != '\n') --start;
    CHECK(strstr(start, tid) && strstr(start, tid) < at);
    // "TASK-PID [CPU] FLAGS SECONDS.MICROS: ": the CPU three digits, the time with six decimals.
    char *bracket = strstr(start, " [");
    CHECK(bracket && bracket[5] == ']' && bracket[6] == ' ' && at[-2] == ':' && at[-9] == '.');
    snprintf(line, sizeof(line), "tracing_mark_write: %s", two);
    CHECK(strstr(text, line));

    // A long write takes what one entry holds.
    static char many[5000];
    memset(many, 'a', sizeof(many));
    long taken = put("trace_marker", many, sizeof(many));
    CHECK(taken > 0 && taken < (long)sizeof(many));
    text = slurp("trace");
    CHECK(text);
    char *body = strstr(text, "tracing_mark_write: aaaa");
    CHECK(body);
    body += strlen("tracing_mark_write: ");
    CHECK((long)strspn(body, "a") == taken && body[taken] == '\n');

    // trace_marker has no read.
    path(p, "trace_marker");
    fd = open(p, O_RDWR);
    CHECK(fd >= 0);
    char c;
    CHECK(read(fd, &c, 1) < 0 && errno == EINVAL);
    close(fd);

    // tracing_on: 0 stops the recording, a write is EBADF; a decimal number only.
    CHECK(put_text("tracing_on", "0\n") == 2);
    CHECK(!strcmp(slurp("tracing_on"), "0\n"));
    CHECK(put_text("trace_marker", "off") == -EBADF);
    CHECK(put_text("tracing_on", "abc") == -EINVAL);
    CHECK(put_text("tracing_on", "0x1") == -EINVAL);
    CHECK(put_text("tracing_on", "2") == 1);
    CHECK(!strcmp(slurp("tracing_on"), "1\n"));
    CHECK(put_text("trace_marker", "on again") == 8);
    CHECK(!strstr(slurp("trace"), "tracing_mark_write: off\n"));

    // Emptied again: the entries are gone.
    path(p, "trace");
    fd = open(p, O_WRONLY | O_TRUNC);
    CHECK(fd >= 0);
    close(fd);
    CHECK(!strstr(slurp("trace"), one));

    if (strict) { // vmia's /sys/kernel/tracing is tracefs: the same ring
        CHECK(statfs("/sys/kernel/tracing", &fs) == 0 && fs.f_type == 0x74726163);
        fd = open("/sys/kernel/tracing/trace_marker", O_WRONLY | O_CLOEXEC);
        CHECK(fd >= 0);
        CHECK(write(fd, "builtin", 7) == 7);
        close(fd);
        CHECK(strstr(slurp("trace"), "tracing_mark_write: builtin\n"));
    }
    finish(1);
    printf("PASSED\n");
    return 0;
}

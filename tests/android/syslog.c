// syslog(2), /proc/kmsg and kernel.dmesg_restrict, as Linux's do_syslog: logd and dmesg read the
// kernel's log so (runtime/refactor/43-android-devices.md, "syslog(2) 与 /proc/kmsg").
//
// Without arguments it does only what leaves the log as it was: the native run reads the host's
// own log. With "own" (the log is the test's: an instance's) it also reads the log away, clears it
// and changes dmesg_restrict, and checks what those do.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/klog.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { CLOSE, OPEN, READ, READ_ALL, READ_CLEAR, CLEAR, CONSOLE_OFF, CONSOLE_ON, CONSOLE_LEVEL, SIZE_UNREAD, SIZE_BUFFER };

static int failures;
static char big[1 << 22];

#define CHECK(cond, ...)                                                                                     \
    do {                                                                                                    \
        if (!(cond)) {                                                                                      \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                                                    \
            printf(__VA_ARGS__);                                                                            \
            printf(" (errno %d)\n", errno);                                                                 \
            ++failures;                                                                                     \
        }                                                                                                   \
    } while (0)

static int sys(int action, char *buffer, int length) {
    errno = 0;
    return klogctl(action, buffer, length);
}

static void log_line(const char *text) {
    int fd = open("/dev/kmsg", O_WRONLY);
    CHECK(fd >= 0, "open /dev/kmsg");
    if (fd < 0) return;
    CHECK(write(fd, text, strlen(text)) == (ssize_t)strlen(text), "write /dev/kmsg");
    close(fd);
}

static int restrict_value(void) {
    FILE *f = fopen("/proc/sys/kernel/dmesg_restrict", "r");
    int value = -1;
    CHECK(f != NULL, "open dmesg_restrict");
    if (f) {
        CHECK(fscanf(f, "%d", &value) == 1, "read dmesg_restrict");
        fclose(f);
    }
    return value;
}

static void set_restrict(int value) {
    int fd = open("/proc/sys/kernel/dmesg_restrict", O_WRONLY);
    CHECK(fd >= 0, "open dmesg_restrict for writing");
    if (fd < 0) return;
    char text[4];
    int n = snprintf(text, sizeof(text), "%d\n", value);
    CHECK(write(fd, text, (size_t)n) == n, "write dmesg_restrict %d", value);
    close(fd);
}

// Whether `text` (of `length` bytes) has `line`, the whole of a line after "<PRI>[SSSSS.UUUUUU] ".
static int has_line(const char *text, int length, unsigned pri, const char *line) {
    char prefix[16];
    int p = snprintf(prefix, sizeof(prefix), "<%u>[", pri);
    size_t n = strlen(line);
    for (int at = 0; at < length;) {
        const char *end = memchr(text + at, '\n', (size_t)(length - at));
        int stop = end ? (int)(end - text) : length;
        const char *s = text + at;
        if (stop - at > p && !memcmp(s, prefix, (size_t)p)) {
            const char *close = memchr(s, ']', (size_t)(stop - at));
            // "%5lu.%06lu": at least five places, a point and six.
            if (close && close - (s + p) >= 12 && close[-7] == '.' && close + 2 + n == text + stop &&
                close[1] == ' ' && !memcmp(close + 2, line, n))
                return 1;
        }
        at = stop + 1;
    }
    return 0;
}

static void unprivileged(int restricted) {
    pid_t child = fork();
    if (!child) {
        if (setgid(65534) || setuid(65534)) _exit(2);
        int bad = 0;
        char buffer[64];
        errno = 0;
        int r = klogctl(SIZE_BUFFER, NULL, 0);
        if (restricted ? !(r == -1 && errno == EPERM) : r <= 0) bad |= 1;
        r = klogctl(READ_ALL, buffer, sizeof(buffer));
        if (restricted ? !(r == -1 && errno == EPERM) : r < 0) bad |= 2;
        r = klogctl(SIZE_UNREAD, NULL, 0);
        if (!(r == -1 && errno == EPERM)) bad |= 4;
        r = klogctl(CLEAR, NULL, 0);
        if (!(r == -1 && errno == EPERM)) bad |= 8;
        r = klogctl(99, NULL, 0); // restricted before it is unknown
        if (!(r == -1 && errno == EPERM)) bad |= 16;
        r = open("/proc/kmsg", O_RDONLY | O_NONBLOCK);
        if (!(r == -1 && errno == EACCES)) bad |= 32;
        _exit(bad);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status), "unprivileged child");
    CHECK(WEXITSTATUS(status) == 0, "unprivileged (restricted %d): failed checks %#x", restricted,
          WEXITSTATUS(status));
}

// What only an instance's own log may go through.
static void own_log(void) {
    // dmesg_restrict: CAP_SYS_ADMIN writes 0 or 1.
    int fd = open("/proc/sys/kernel/dmesg_restrict", O_WRONLY);
    CHECK(fd >= 0 && write(fd, "2\n", 2) == -1 && errno == EINVAL, "dmesg_restrict 2 is EINVAL");
    if (fd >= 0) close(fd);
    set_restrict(0);
    CHECK(restrict_value() == 0, "dmesg_restrict is 0");
    unprivileged(0);
    set_restrict(1);
    CHECK(restrict_value() == 1, "dmesg_restrict is 1");
    unprivileged(1);
    set_restrict(0);

    // CLEAR: READ_ALL starts after it.
    CHECK(sys(CLEAR, NULL, 0) == 0, "CLEAR");
    CHECK(sys(READ_ALL, big, sizeof(big)) == 0, "READ_ALL after CLEAR is empty");
    log_line("<6>after clear\n");
    int n = sys(READ_ALL, big, sizeof(big));
    CHECK(n > 0 && has_line(big, n, 14, "after clear"), "READ_ALL after a record: %d", n);
    // READ_ALL keeps the newest records that fit whole.
    log_line("<6>second\n");
    int whole = sys(READ_ALL, big, sizeof(big));
    char *small = big + (1 << 21);
    int newest = sys(READ_ALL, small, whole - 1);
    CHECK(newest > 0 && newest < whole && has_line(small, newest, 14, "second") &&
              !has_line(small, newest, 14, "after clear"), "READ_ALL of less keeps the newest: %d of %d", newest, whole);
    // READ_CLEAR: what READ_ALL gives, and the clear.
    CHECK(sys(READ_CLEAR, big, sizeof(big)) == whole, "READ_CLEAR");
    CHECK(sys(READ_ALL, big, sizeof(big)) == 0, "READ_ALL after READ_CLEAR is empty");

    // READ takes what the one reader has not read; SIZE_UNREAD counts its bytes.
    int unread = sys(SIZE_UNREAD, NULL, 0);
    CHECK(unread > 0, "SIZE_UNREAD: %d", unread);
    while (unread > 0) {
        n = sys(READ, big, sizeof(big));
        CHECK(n > 0 && n <= unread, "READ: %d of %d", n, unread);
        if (n <= 0) break;
        unread -= n;
    }
    CHECK(sys(SIZE_UNREAD, NULL, 0) == 0, "SIZE_UNREAD after reading all");
    // A record read in part: the rest comes next.
    log_line("<5>partial record\n");
    int full = sys(SIZE_UNREAD, NULL, 0);
    char first[8], rest[128];
    CHECK(sys(READ, first, 5) == 5, "READ of 5");
    CHECK(sys(SIZE_UNREAD, NULL, 0) == full - 5, "SIZE_UNREAD after a part");
    n = sys(READ, rest, sizeof(rest));
    CHECK(n == full - 5, "READ of the rest: %d of %d", n, full - 5);
    char joined[160];
    memcpy(joined, first, 5);
    if (n > 0) memcpy(joined + 5, rest, (size_t)n);
    CHECK(n > 0 && has_line(joined, 5 + n, 13, "partial record"), "the parts make the record");
    // Each line of a record has the prefix.
    log_line("<3>one\ntwo\n");
    n = sys(READ, big, sizeof(big));
    CHECK(n > 0 && has_line(big, n, 11, "one") && has_line(big, n, 11, "two"), "both lines prefixed: %.*s",
          n > 0 ? n : 0, big);

    // READ waits for a record.
    pid_t writer = fork();
    if (!writer) {
        usleep(200000);
        log_line("<4>late\n");
        _exit(0);
    }
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    n = sys(READ, big, sizeof(big));
    clock_gettime(CLOCK_MONOTONIC, &t1);
    long waited = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
    CHECK(n > 0 && has_line(big, n, 12, "late") && waited >= 100, "READ waited %ld ms for %d bytes", waited, n);
    waitpid(writer, NULL, 0);

    // /proc/kmsg is the same reader.
    fd = open("/proc/kmsg", O_RDONLY | O_NONBLOCK);
    CHECK(fd >= 0, "open /proc/kmsg");
    if (fd >= 0) {
        CHECK(read(fd, big, sizeof(big)) == -1 && errno == EAGAIN, "/proc/kmsg read with nothing unread");
        struct pollfd p = {.fd = fd, .events = POLLIN};
        CHECK(poll(&p, 1, 0) == 0, "/proc/kmsg poll with nothing unread");
        log_line("<6>through proc\n");
        CHECK(poll(&p, 1, 1000) == 1 && (p.revents & POLLIN), "/proc/kmsg poll with a record");
        n = (int)read(fd, big, sizeof(big));
        CHECK(n > 0 && has_line(big, n, 14, "through proc"), "/proc/kmsg read: %d", n);
        CHECK(sys(SIZE_UNREAD, NULL, 0) == 0, "/proc/kmsg read for syslog too");
        close(fd);
    }
    CHECK(sys(CONSOLE_OFF, NULL, 0) == 0 && sys(CONSOLE_ON, NULL, 0) == 0 && sys(CONSOLE_LEVEL, NULL, 4) == 0,
          "console actions");
}

int main(int argc, char **argv) {
    int own = argc > 1 && !strcmp(argv[1], "own");
    if (getuid() != 0) {
        printf("SKIP: needs root\n");
        return 0;
    }
    int size = sys(SIZE_BUFFER, NULL, 0);
    CHECK(size > 0, "SIZE_BUFFER: %d", size);
    CHECK(sys(READ_ALL, big, 0) == 0, "READ_ALL of nothing");
    CHECK(sys(READ_ALL, NULL, 16) == -1 && errno == EINVAL, "READ_ALL without a buffer");
    CHECK(sys(READ_ALL, big, -1) == -1 && errno == EINVAL, "READ_ALL of a negative length");
    CHECK(sys(READ, big, -1) == -1 && errno == EINVAL, "READ of a negative length");
    CHECK(sys(99, NULL, 0) == -1 && errno == EINVAL, "an unknown action");
    CHECK(sys(CONSOLE_LEVEL, NULL, 0) == -1 && errno == EINVAL, "CONSOLE_LEVEL 0");
    CHECK(sys(CONSOLE_LEVEL, NULL, 9) == -1 && errno == EINVAL, "CONSOLE_LEVEL 9");
    CHECK(sys(SIZE_UNREAD, NULL, 0) >= 0, "SIZE_UNREAD");
    CHECK(sys(OPEN, NULL, 0) == 0 && sys(CLOSE, NULL, 0) == 0, "OPEN and CLOSE");

    struct stat st;
    CHECK(stat("/proc/kmsg", &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0777) == 0400 && st.st_uid == 0,
          "/proc/kmsg is root's, 0400: %o", st.st_mode);

    log_line("<5>vmia syslog check\n");
    int n = sys(READ_ALL, big, sizeof(big));
    CHECK(n > 0 && has_line(big, n, 13, "vmia syslog check"), "READ_ALL has the record: %d", n);
    CHECK(sys(READ_ALL, (char *)8, n) == -1 && errno == EFAULT, "READ_ALL to a bad address");

    unprivileged(restrict_value() == 1);
    if (own) own_log();
    if (failures) return 1;
    printf("PASSED\n");
    return 0;
}

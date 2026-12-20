// /dev/kmsg, the kernel's log (runtime/core/fs/kmsg.h): a write is one record, its level from a
// "<N>" prefix; a read is one record, "PRI,SEQ,USEC,FLAGS;TEXT\n" with unprintable bytes as \xNN;
// each open file description reads from its own position, which lseek moves (SEEK_SET, SEEK_END)
// and a fork's child shares; poll says when a record is there; a blocked read wakes when another
// process writes; a buffer too small for the record is EINVAL and passes it over; a reader the writers overtook gets
// EPIPE once, then the oldest record left. Natively the log is the host kernel's, which others
// write to as well: the checks look only at their own records, and open a writer for every few
// lines, as Linux limits each open file to 10 lines in 5 seconds (printk.devkmsg=ratelimit).
// Natively it needs to write the host's log (root): without, it says it skipped. Overtaking a
// reader writes more than the log holds, a megabyte or more of a host's: only with the argument
// "overtake" (tests/linux/run.sh gives it under the worker; natively it was run by hand).
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;

static void fail(const char *what) {
    printf("FAIL %s (errno %d)\n", what, errno);
    ++failures;
}

static char tag[32]; // this run's, so that only its own records count

// One line to the log, through a writer of its own (the rate limit is per open file).
static int log_line(const char *line) {
    int fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = write(fd, line, strlen(line));
    int saved = errno;
    close(fd);
    errno = saved;
    return n == (ssize_t)strlen(line) ? 0 : -1;
}

// The next record of this run's from `fd` (O_NONBLOCK), its text after "PRI,SEQ,USEC,FLAGS;" in
// *text: the record's length, 0 when there is none, or -1 with errno.
static ssize_t next_own(int fd, char *record, size_t size, char **text) {
    for (;;) {
        ssize_t n = read(fd, record, size - 1);
        if (n < 0) return errno == EAGAIN ? 0 : -1;
        record[n] = 0;
        char *semicolon = strchr(record, ';');
        if (semicolon && strstr(semicolon, tag) == semicolon + 1) {
            *text = semicolon + 1;
            return n;
        }
    }
}

static unsigned record_pri(const char *record) { return (unsigned)strtoul(record, NULL, 10); }

int main(int argc, char **argv) {
    int overtake = argc > 1 && !strcmp(argv[1], "overtake");
    snprintf(tag, sizeof(tag), "vmia-kmsg-%d:", (int)getpid());
    int reader = open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (reader < 0) {
        printf("SKIPPED: /dev/kmsg cannot be read (errno %d)\n", errno);
        return 0;
    }
    if (lseek(reader, 0, SEEK_END) != 0) fail("lseek SEEK_END");
    char line[1200], record[8192], *text;
    snprintf(line, sizeof(line), "<5>%s one\n", tag);
    if (log_line(line)) {
        if (errno == EACCES || errno == EPERM) {
            printf("SKIPPED: /dev/kmsg cannot be written (errno %d)\n", errno);
            return 0;
        }
        fail("write");
    }
    struct pollfd p = {.fd = reader, .events = POLLIN};
    if (poll(&p, 1, 1000) != 1 || !(p.revents & POLLIN)) fail("poll: a record is there");
    // <5> with no facility: LOG_USER's (1 << 3) | 5.
    if (next_own(reader, record, sizeof(record), &text) <= 0 || record_pri(record) != 13 ||
        strcmp(text + strlen(tag), " one\n"))
        fail("read: 13,...;TAG one");
    // Without a prefix: LOG_USER and the default level 4. Unprintable bytes and backslashes are
    // \xNN. Without a trailing newline the record is not final: it is read once the next comes.
    snprintf(line, sizeof(line), "%s two\\\001", tag);
    if (log_line(line)) fail("write without a prefix");
    if (next_own(reader, record, sizeof(record), &text) != 0) fail("a record without a newline is not read yet");
    // A facility of its own: <14> is LOG_USER | 6 too, <30> LOG_DAEMON (3) | 6.
    snprintf(line, sizeof(line), "<30>%s three\n", tag);
    if (log_line(line)) fail("write three");
    if (next_own(reader, record, sizeof(record), &text) <= 0 || record_pri(record) != 12 ||
        strcmp(text + strlen(tag), " two\\x5c\\x01\n"))
        fail("read: 12,...;TAG two\\x5c\\x01");
    if (next_own(reader, record, sizeof(record), &text) <= 0 || record_pri(record) != 30)
        fail("read: 30,...;TAG three");
    if (next_own(reader, record, sizeof(record), &text) != 0) fail("read: nothing more");

    // A buffer too small for the record: EINVAL, and the reader is past it, as Linux's is.
    snprintf(line, sizeof(line), "<6>%s four\n", tag);
    if (lseek(reader, 0, SEEK_END) != 0) fail("lseek SEEK_END before four");
    if (log_line(line)) fail("write four");
    char small[8];
    errno = 0;
    if (read(reader, small, sizeof(small)) >= 0 || errno != EINVAL) fail("a small buffer: EINVAL");
    else if (next_own(reader, record, sizeof(record), &text) != 0) fail("the record a small buffer met is passed over");

    // A fork's child shares the description, and with it the position: what it reads, the parent
    // does not read again. A read that waits wakes when another process writes.
    int blocking = open("/dev/kmsg", O_RDONLY | O_CLOEXEC);
    if (blocking < 0 || lseek(blocking, 0, SEEK_END) != 0) fail("open, SEEK_END");
    pid_t child = fork();
    if (child == 0) {
        for (;;) {
            ssize_t n = read(blocking, record, sizeof(record) - 1);
            if (n <= 0) _exit(2);
            record[n] = 0;
            if (strstr(record, tag) && strstr(record, " five")) _exit(0);
        }
    }
    usleep(200 * 1000); // the child waits in its read
    snprintf(line, sizeof(line), "<6>%s five\n", tag);
    if (log_line(line)) fail("write five");
    int status = 0;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status))
        fail("a blocked read in another process wakes for a write");
    fcntl(blocking, F_SETFL, O_NONBLOCK);
    if (next_own(blocking, record, sizeof(record), &text) != 0) fail("the child's read moved the shared position");
    close(blocking);

    // A reader the writers overtake: EPIPE once, with POLLERR | POLLPRI before, then the oldest
    // record left. Lines of 1000 bytes until it is overtaken (the log holds 128 KiB under the
    // worker, more natively), at most 64 MiB of them.
    if (!overtake) goto done;
    int behind = open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (behind < 0 || lseek(behind, 0, SEEK_SET) != 0) fail("open, SEEK_SET");
    memset(line, 'x', 1000);
    memcpy(line, "<7>", 3);
    memcpy(line + 3, tag, strlen(tag));
    line[999] = '\n';
    line[1000] = 0;
    int overtaken = 0;
    for (int i = 0; i < 65536 && !overtaken; i += 8) {
        int fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
        for (int j = 0; j < 8; ++j)
            if (fd < 0 || write(fd, line, 1000) != 1000) fail("write 1000 bytes");
        close(fd);
        struct pollfd q = {.fd = behind, .events = POLLIN | POLLPRI};
        overtaken = poll(&q, 1, 0) == 1 && (q.revents & (POLLERR | POLLPRI)) == (POLLERR | POLLPRI);
    }
    if (!overtaken) fail("poll: POLLERR | POLLPRI once overtaken");
    errno = 0;
    if (read(behind, record, sizeof(record)) != -1 || errno != EPIPE) fail("read: EPIPE once overtaken");
    if (read(behind, record, sizeof(record)) <= 0) fail("read: the oldest record after EPIPE");
    close(behind);
done:
    close(reader);
    printf("%s\n", failures ? "FAILED" : "PASSED");
    return failures != 0;
}

// Reopen an anonymous pipe with new access and status flags through either end.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int reopen_end(int source, int flags) {
    char path[48];
    snprintf(path, sizeof(path), "/proc/self/fd/%d", source);
    return open(path, flags);
}

static int fail(const char *what) {
    fprintf(stderr, "%s: %s\n", what, strerror(errno));
    return 1;
}

int main(int argc, char **argv) {
    if (argc > 2) return 2;
    int ends[2];
    if (pipe2(ends, O_NONBLOCK)) return fail("pipe");
    int writer = reopen_end(ends[0], O_WRONLY | O_CLOEXEC);
    int both = reopen_end(ends[1], O_RDWR | O_NONBLOCK);
    if (writer < 0 || both < 0) return fail("reopen write-only and read-write");
    enum { FLAGS = O_ACCMODE | O_NONBLOCK };
    if ((fcntl(writer, F_GETFL) & FLAGS) != O_WRONLY ||
        (fcntl(both, F_GETFL) & FLAGS) != (O_RDWR | O_NONBLOCK) ||
        fcntl(writer, F_GETFD) != FD_CLOEXEC ||
        (fcntl(ends[0], F_GETFL) & FLAGS) != (O_RDONLY | O_NONBLOCK) ||
        (fcntl(ends[1], F_GETFL) & FLAGS) != (O_WRONLY | O_NONBLOCK))
        return fail("reopen access mode and independent status flags");
    int writer2 = reopen_end(both, O_WRONLY | O_NONBLOCK);
    if (writer2 < 0 || (fcntl(writer2, F_GETFL) & FLAGS) != (O_WRONLY | O_NONBLOCK))
        return fail("reopen a second writer");
    struct stat reader_inode, both_inode;
    if (fstat(ends[0], &reader_inode) || fstat(both, &both_inode) || reader_inode.st_ino != both_inode.st_ino)
        return fail("same pipe inode");
    if (write(writer, "a", 1) != 1 || write(both, "b", 1) != 1 || write(writer2, "c", 1) != 1)
        return fail("write through the reopened descriptions");
    puts("ready: pipe reopened with three access modes");
    fflush(stdout);
    if (argc == 2)
        while (access(argv[1], F_OK)) usleep(10000);

    if ((fcntl(writer, F_GETFL) & FLAGS) != O_WRONLY ||
        (fcntl(writer2, F_GETFL) & FLAGS) != (O_WRONLY | O_NONBLOCK) ||
        (fcntl(both, F_GETFL) & FLAGS) != (O_RDWR | O_NONBLOCK) ||
        fcntl(writer2, F_SETFL, 0) || (fcntl(ends[1], F_GETFL) & FLAGS) != (O_WRONLY | O_NONBLOCK))
        return fail("independent flags after resume");
    char byte, tail[2];
    if (read(writer, &byte, 1) != -1 || errno != EBADF)
        return fail("write-only read must fail");
    if (read(both, &byte, 1) != 1 || byte != 'a' ||
        read(ends[0], tail, sizeof(tail)) != sizeof(tail) || memcmp(tail, "bc", sizeof(tail)))
        return fail("shared ordered queue");

    if (close(ends[1]) || close(writer) || close(writer2)) return fail("close write-only ends");
    struct pollfd reader = {.fd = ends[0], .events = POLLIN};
    if (poll(&reader, 1, 0) != 0 || read(ends[0], &byte, 1) != -1 || errno != EAGAIN)
        return fail("read-write end must still count as a writer");
    if (close(ends[0]) || write(both, "d", 1) != 1 || read(both, &byte, 1) != 1 || byte != 'd')
        return fail("sole read-write end must count as reader and writer");
    int final_reader = reopen_end(both, O_RDONLY | O_NONBLOCK);
    if (final_reader < 0 || close(both) || read(final_reader, &byte, 1) != 0 || close(final_reader))
        return fail("read-write close must release its writer count");

    if (pipe(ends) || close(ends[0])) return fail("create a pipe with no reader");
    writer = reopen_end(ends[1], O_WRONLY | O_NONBLOCK);
    if (writer < 0 || (fcntl(writer, F_GETFL) & FLAGS) != (O_WRONLY | O_NONBLOCK) || close(writer))
        return fail("nonblocking reopen of anonymous writer without a reader");
    writer = reopen_end(ends[1], O_WRONLY);
    if (writer < 0 || close(writer) || close(ends[1])) return fail("blocking reopen of anonymous writer");
    puts("PASSED: reopened access modes, independent flags, shared queue and peer lifetime");
    return 0;
}

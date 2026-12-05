// Both ends of an anonymous pipe share its inode mode and retain their open access.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int fail(const char *what) {
    fprintf(stderr, "%s: %s\n", what, strerror(errno));
    return 1;
}

int main(int argc, char **argv) {
    if (argc > 2 || geteuid() == 0) return 2;
    int ends[2];
    if (pipe2(ends, O_NONBLOCK)) return fail("pipe2");
    struct stat reader, writer;
    if (fstat(ends[0], &reader) || fstat(ends[1], &writer) ||
        (reader.st_mode & 07777) != 0600 || writer.st_ino != reader.st_ino)
        return fail("initial pipe inode");
    if (fchmod(ends[1], 0000)) return fail("chmod through writer");
    puts("ready: pipe mode 0000");
    fflush(stdout);
    if (argc == 2)
        while (access(argv[1], F_OK)) usleep(10000);

    if (fstat(ends[0], &reader) || fstat(ends[1], &writer) ||
        !S_ISFIFO(reader.st_mode) || reader.st_mode != writer.st_mode || (reader.st_mode & 07777))
        return fail("shared inode mode");
    char path[48], byte;
    snprintf(path, sizeof(path), "/proc/self/fd/%d", ends[1]);
    int reopened = open(path, O_RDONLY | O_NONBLOCK);
    if (reopened >= 0 || errno != EACCES) return fail("mode must deny a new open");
    if (write(ends[1], "x", 1) != 1 || read(ends[0], &byte, 1) != 1 || byte != 'x')
        return fail("existing ends must retain access");
    if (fchmod(ends[0], 0400)) return fail("chmod through reader");
    reopened = open(path, O_RDONLY | O_NONBLOCK);
    if (reopened < 0 || fstat(reopened, &reader) || fstat(ends[1], &writer) ||
        reader.st_mode != writer.st_mode || (writer.st_mode & 07777) != 0400 ||
        write(ends[1], "y", 1) != 1 || read(reopened, &byte, 1) != 1 || byte != 'y')
        return fail("mode must allow a new read end on the same inode and queue");
    if (close(reopened) || close(ends[1]) || close(ends[0])) return fail("close");
    puts("PASSED: pipe inode mode, reopen access and existing descriptions");
    return 0;
}

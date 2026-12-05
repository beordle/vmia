// A named FIFO retains its opening flags separately from mutable status and descriptor flags.
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__x86_64__)
enum { LINUX_LARGEFILE = 00100000 };
#else
enum { LINUX_LARGEFILE = 00400000 };
#endif

static int fail(const char *operation) {
    perror(operation);
    return 1;
}

int main(void) {
    const char *directory = getenv("TEST_TMPDIR");
    if (!directory) directory = "/tmp";
    char path[256];
    int size = snprintf(path, sizeof(path), "%s/fifo-open-flags-XXXXXX", directory);
    if (size < 0 || (size_t)size >= sizeof(path)) return 2;
    int temporary = mkstemp(path);
    if (temporary < 0 || close(temporary) || unlink(path) || mkfifo(path, 0600)) return fail("make FIFO");
    int reader = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    int writer = open(path, O_WRONLY | O_NONBLOCK);
    int error = unlink(path);
    if (reader < 0 || writer < 0 || error) return fail("open FIFO");
    int alias = dup(writer);
    if (alias < 0) return fail("duplicate writer");

    int read_flags = fcntl(reader, F_GETFL), write_flags = fcntl(writer, F_GETFL);
    printf("FIFO before F_SETFL reader=%#o writer=%#o\n", read_flags, write_flags);
    if (read_flags != (LINUX_LARGEFILE | O_NONBLOCK) ||
        write_flags != (LINUX_LARGEFILE | O_NONBLOCK | O_WRONLY) ||
        fcntl(reader, F_GETFD) != FD_CLOEXEC || fcntl(writer, F_GETFD) != 0) return 1;
    if (fcntl(alias, F_SETFL, O_APPEND)) return fail("set alias flags");
    int changed = fcntl(writer, F_GETFL);
    printf("FIFO after F_SETFL reader=%#o writer=%#o\n", fcntl(reader, F_GETFL), changed);
    if (changed != (LINUX_LARGEFILE | O_WRONLY | O_APPEND) ||
        fcntl(alias, F_GETFL) != changed || fcntl(reader, F_GETFL) != read_flags) return 1;
    if (close(alias) || close(writer) || close(reader)) return fail("close FIFO");

    int anonymous[2];
    if (pipe2(anonymous, O_NONBLOCK | O_CLOEXEC)) return fail("pipe2");
    int anonymous_flags = fcntl(anonymous[1], F_GETFL);
    printf("anonymous pipe writer=%#o\n", anonymous_flags);
    if (anonymous_flags != (O_WRONLY | O_NONBLOCK) || fcntl(anonymous[1], F_GETFD) != FD_CLOEXEC) return 1;
    return close(anonymous[0]) || close(anonymous[1]) ? fail("close pipe") : 0;
}

// The in-memory pipe used by hosts that cannot fork (core/event/pipe.c).

#include "check.h"
#include "errno_map.h"
#include "core/event/pipe.h"

#include <string.h>

static GuestFdResource at(GuestFdTable *files, int fd) { return *guest_fd_get(files, fd); }

int main(void) {
    GuestFdTable files;
    guest_fd_table_init(&files);
    int fds[2];
    CHECK_EQ(kernel_pipe_create(&files, KOPEN_NONBLOCK | KOPEN_CLOEXEC, fds), 0);
    CHECK(fds[0] >= 0 && fds[1] >= 0 && fds[0] != fds[1]);
    CHECK_EQ(guest_fd_get_flags(&files, fds[0]), GUEST_FD_CLOEXEC);

    char buf[64];
    CHECK_EQ(kernel_file_read(at(&files, fds[0]), buf, sizeof(buf), NULL), -LINUX_EAGAIN);
    CHECK_EQ(kernel_file_write(at(&files, fds[1]), "hello", 5, NULL), 5);
    CHECK_EQ(kernel_file_write(at(&files, fds[1]), " world", 6, NULL), 6);
    // A read returns what is buffered, in order, across writes.
    CHECK_EQ(kernel_file_read(at(&files, fds[0]), buf, 3, NULL), 3);
    CHECK(!memcmp(buf, "hel", 3));
    CHECK_EQ(kernel_file_read(at(&files, fds[0]), buf, sizeof(buf), NULL), 8);
    CHECK(!memcmp(buf, "lo world", 8));

    // A full pipe refuses a non-blocking write instead of splitting a PIPE_BUF-sized one.
    static char chunk[KERNEL_PIPE_CAP];
    CHECK_EQ(kernel_file_write(at(&files, fds[1]), chunk, sizeof(chunk), NULL), KERNEL_PIPE_CAP);
    CHECK_EQ(kernel_file_write(at(&files, fds[1]), "x", 1, NULL), -LINUX_EAGAIN);
    CHECK_EQ(kernel_file_read(at(&files, fds[0]), chunk, sizeof(chunk), NULL), KERNEL_PIPE_CAP);

    // Closing the write end turns an empty read into end of file.
    CHECK_EQ(guest_fd_close(&files, fds[1]), 0);
    CHECK_EQ(kernel_file_read(at(&files, fds[0]), buf, sizeof(buf), NULL), 0);

    // Writing after the read end is gone fails with EPIPE.
    CHECK_EQ(kernel_pipe_create(&files, KOPEN_NONBLOCK, fds), 0);
    CHECK_EQ(guest_fd_close(&files, fds[0]), 0);
    CHECK_EQ(kernel_file_write(at(&files, fds[1]), "x", 1, NULL), -LINUX_EPIPE);

    // Closing the last end of each pipe releases it (checked by the leak sanitizer).
    for (int fd = 0; fd < GUEST_FD_LIMIT; ++fd)
        if (guest_fd_get(&files, fd)) CHECK_EQ(guest_fd_close(&files, fd), 0);
    return check_result();
}

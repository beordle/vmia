// A pipe's buffer slots and capacity are shared by both ends and across fork.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

enum { PAGE = 4096, LARGE_CAPACITY = 128 * 1024 };

static int check_fragmented_shrink(void) {
    int ends[2];
    char page[PAGE], byte;
    const char tail = 'b';
    memset(page, 'a', sizeof(page));
    if (pipe2(ends, O_NONBLOCK) || fcntl(ends[0], F_SETPIPE_SZ, 2 * PAGE) != 2 * PAGE ||
        write(ends[1], page, sizeof(page)) != sizeof(page) || write(ends[1], &tail, 1) != 1 ||
        read(ends[0], page, sizeof(page) - 1) != sizeof(page) - 1)
        return 1;
    int queued = -1;
    if (ioctl(ends[0], FIONREAD, &queued) || queued != 2) return 1;
    if (fcntl(ends[1], F_SETPIPE_SZ, PAGE) != -1 || errno != EBUSY ||
        fcntl(ends[0], F_GETPIPE_SZ) != 2 * PAGE)
        return 1;
    if (read(ends[0], &byte, 1) != 1 || byte != 'a' ||
        fcntl(ends[1], F_SETPIPE_SZ, PAGE) != PAGE ||
        fcntl(ends[0], F_GETPIPE_SZ) != PAGE || read(ends[0], &byte, 1) != 1 || byte != 'b')
        return 1;
    return close(ends[0]) || close(ends[1]);
}

static int check_grow_wakes_writer(void) {
    int ends[2], done[2];
    char page[PAGE];
    memset(page, 'x', sizeof(page));
    if (pipe(ends) || pipe(done) || fcntl(ends[0], F_SETPIPE_SZ, PAGE) != PAGE ||
        write(ends[1], page, sizeof(page)) != sizeof(page))
        return 1;
    pid_t child = fork();
    if (child < 0) return 1;
    if (child == 0) {
        close(ends[0]);
        close(done[0]);
        if (write(done[1], "r", 1) != 1 || write(ends[1], "y", 1) != 1 ||
            write(done[1], "d", 1) != 1)
            _exit(1);
        _exit(0);
    }
    close(done[1]);
    char reply;
    if (read(done[0], &reply, 1) != 1 || reply != 'r') return 1;
    struct pollfd completion = {.fd = done[0], .events = POLLIN};
    if (poll(&completion, 1, 100) != 0 ||
        fcntl(ends[0], F_SETPIPE_SZ, LARGE_CAPACITY) != LARGE_CAPACITY ||
        poll(&completion, 1, 5000) != 1 || read(done[0], &reply, 1) != 1 || reply != 'd')
        return 1;
    int status;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) ||
        fcntl(ends[1], F_GETPIPE_SZ) != LARGE_CAPACITY)
        return 1;

    if (fcntl(ends[1], F_SETFL, O_NONBLOCK)) return 1;
    for (int i = 0; i < 16; ++i) {
        if (write(ends[1], page, sizeof(page)) != sizeof(page)) return 1;
    }
    int queued = -1;
    if (ioctl(ends[0], FIONREAD, &queued) || queued != 17 * PAGE + 1) return 1;
    return close(done[0]) || close(ends[1]) || close(ends[0]);
}

int main(void) {
    if (check_fragmented_shrink()) {
        fprintf(stderr, "fragmented shrink failed, errno %d\n", errno);
        return 1;
    }
    if (check_grow_wakes_writer()) {
        fprintf(stderr, "growth or writer wake failed, errno %d\n", errno);
        return 1;
    }
    puts("occupied slots prevent shrink; growth to 128 KiB wakes a blocked writer");
    return 0;
}

// poll and ppoll read the input array and write only its revents fields, in order.
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static long poll_now(void *fds, size_t count, int precise) {
    struct timespec timeout = {0};
    return precise ? syscall(SYS_ppoll, fds, count, &timeout, NULL, 0) :
                     syscall(SYS_poll, fds, count, 0);
}

static int check_copyout(int precise, char *pair, size_t page, int ready_fd, int closed_fd) {
    char *split = pair + page - offsetof(struct pollfd, revents);
    struct pollfd record = {.fd = ready_fd, .events = POLLIN, .revents = -1};
    memcpy(split, &record, sizeof(record));
    if (mprotect(pair, page, PROT_READ) || poll_now(split, 1, precise) != 1) return 1;
    memcpy(&record, split, sizeof(record));
    if (record.fd != ready_fd || record.events != POLLIN || record.revents != POLLIN ||
        mprotect(pair, page, PROT_READ | PROT_WRITE))
        return 1;

    struct pollfd *fds = (void *)(pair + page - sizeof(*fds));
    fds[0] = (struct pollfd){.fd = closed_fd, .events = POLLIN, .revents = -1};
    fds[1] = (struct pollfd){.fd = -1, .events = POLLOUT, .revents = -1};
    if (mprotect(pair + page, page, PROT_READ)) return 1;
    errno = 0;
    long result = poll_now(fds, 2, precise);
    if (result != -1 || errno != EFAULT || fds[0].revents != POLLNVAL ||
        fds[0].fd != closed_fd || fds[0].events != POLLIN ||
        fds[1].fd != -1 || fds[1].events != POLLOUT || fds[1].revents != -1)
        return 1;
    return mprotect(pair + page, page, PROT_READ | PROT_WRITE) != 0;
}

int main(void) {
    int ends[2], gone[2];
    if (pipe(ends) || pipe(gone) || close(gone[0]) || close(gone[1]) || write(ends[1], "x", 1) != 1)
        return 1;
    long page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0) return 1;
    size_t page = (size_t)page_size;
    char *pair = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (pair == MAP_FAILED) return 1;
    for (int precise = 0; precise <= 1; ++precise) {
        if (check_copyout(precise, pair, page, ends[0], gone[0])) {
            fprintf(stderr, "%s revents copyout failed: %s\n", precise ? "ppoll" : "poll", strerror(errno));
            return 1;
        }
    }
    if (munmap(pair, 2 * page) || close(ends[0]) || close(ends[1])) return 1;
    puts("PASSED: poll and ppoll write only revents, including ordered copyout before a fault");
    return 0;
}

// Eventfd reads can scatter a counter; writev presents each iovec as a scalar write.
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <unistd.h>

int main(void) {
    int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (fd < 0) return 1;
    uint64_t words[2] = {7, 19};
    struct iovec split[2] = {
        {.iov_base = words, .iov_len = 4},
        {.iov_base = (char *)words + 4, .iov_len = 4},
    };
    struct iovec input[2] = {
        {.iov_base = words, .iov_len = sizeof(uint64_t)},
        {.iov_base = words + 1, .iov_len = sizeof(uint64_t)},
    };
    if (write(fd, words, sizeof(words)) != -1 || errno != EINVAL ||
        writev(fd, split, 2) != -1 || errno != EINVAL ||
        write(fd, words, 4) != -1 || errno != EINVAL) {
        fputs("invalid write length did not return EINVAL\n", stderr);
        return 1;
    }
    split[0].iov_len = 0;
    split[1] = input[1];
    if (writev(fd, split, 2) != -1 || errno != EINVAL) return 1;
    split[1].iov_len = 0;
    if (writev(fd, split, 2) != 0) return 1;

    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    char *guard = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (guard == MAP_FAILED || mprotect(guard + page, page, PROT_NONE) ||
        write(fd, guard + page - 8, 16) != -1 || errno != EINVAL ||
        write(fd, guard + page - 4, 8) != -1 || errno != EFAULT || munmap(guard, 2 * page)) {
        fputs("requested write size and inaccessible memory returned the wrong error\n", stderr);
        return 1;
    }

    struct pollfd readable = {.fd = fd, .events = POLLIN};
    if (poll(&readable, 1, 0) != 0 || read(fd, words, sizeof(words)) != -1 || errno != EAGAIN) {
        fputs("invalid writes made an empty eventfd readable\n", stderr);
        return 1;
    }
    uint64_t scattered = 0;
    split[0] = (struct iovec){.iov_base = &scattered, .iov_len = 4};
    split[1] = (struct iovec){.iov_base = (char *)&scattered + 4, .iov_len = 4};
    if (writev(fd, input, 2) != sizeof(words) ||
        readv(fd, split, 2) != sizeof(uint64_t) || scattered != 26) {
        fputs("two full writes and one scattered read did not round trip\n", stderr);
        return 1;
    }
    input[1].iov_len = 4;
    if (writev(fd, input, 2) != sizeof(uint64_t)) {
        fputs("writev did not return the bytes written before the invalid segment\n", stderr);
        return 1;
    }
    uint64_t output[2] = {0, UINT64_MAX};
    if (read(fd, output, sizeof(output)) != sizeof(uint64_t) ||
        output[0] != 7 || output[1] != UINT64_MAX || close(fd)) {
        fputs("oversized read did not consume exactly one counter\n", stderr);
        return 1;
    }
    puts("PASSED: eventfd write records, partial writev, readv, and no counter change on rejection");
    return 0;
}

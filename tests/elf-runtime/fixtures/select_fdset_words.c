// The raw 64-bit select ABI copies complete words and scans only bits below nfds.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static long select_now(int nfds, void *read_set, int precise) {
    struct timeval timeval = {0};
    struct timespec timespec = {0};
    return precise ? syscall(SYS_pselect6, nfds, read_set, NULL, NULL, &timespec, NULL) :
                     syscall(SYS_select, nfds, read_set, NULL, NULL, &timeval);
}

static int check_words(int ready_fd, int high_fd, int precise, char *boundary) {
    const uint64_t bit = UINT64_C(1) << ready_fd;
    uint64_t words[2] = {bit | (UINT64_C(1) << 63), UINT64_MAX};
    if (select_now(ready_fd + 1, words, precise) != 1 || words[0] != bit || words[1] != UINT64_MAX) {
        fputs("the rounded output word must clear bits above nfds and the following word must stay intact\n", stderr);
        return 1;
    }
    uint64_t high_bit = UINT64_C(1) << (high_fd - 64);
    uint64_t wide[3] = {bit, high_bit | (UINT64_C(1) << 63), UINT64_MAX};
    if (select_now(high_fd + 1, wide, precise) != 2 ||
        wide[0] != bit || wide[1] != high_bit || wide[2] != UINT64_MAX) {
        fputs("the second fd-set word must report its ready descriptor and clear the unused bits\n", stderr);
        return 1;
    }

    size_t bytes_for_bits = ((size_t)ready_fd + 8) / 8;
    unsigned char *short_set = (void *)(boundary - bytes_for_bits);
    for (size_t i = 0; i < bytes_for_bits; ++i) short_set[i] = 0;
    short_set[ready_fd / 8] = (unsigned char)(1u << (ready_fd % 8));
    errno = 0;
    if (select_now(ready_fd + 1, short_set, precise) != -1 || errno != EFAULT) {
        fputs("a word that crosses into an unreadable page must fail with EFAULT\n", stderr);
        return 1;
    }
    return 0;
}

int main(void) {
    int ends[2];
    if (pipe(ends) || ends[0] >= 56 || write(ends[1], "x", 1) != 1) return 1;
    int high_fd = fcntl(ends[0], F_DUPFD_CLOEXEC, 64);
    if (high_fd < 64 || high_fd >= 127) return 1;
    long page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0) return 1;
    size_t page = (size_t)page_size;
    char *pages = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (pages == MAP_FAILED || mprotect(pages + page, page, PROT_NONE)) return 1;
    if (check_words(ends[0], high_fd, 0, pages + page) || check_words(ends[0], high_fd, 1, pages + page)) return 1;
    if (munmap(pages, 2 * page) || close(high_fd) || close(ends[0]) || close(ends[1])) return 1;
    puts("PASSED: select and pselect6 copy complete fd-set words");
    return 0;
}

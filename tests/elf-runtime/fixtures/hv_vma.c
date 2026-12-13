// Repeated user-buffer checks across an address space fragmented by mprotect.
// Setup and teardown are outside the timed pipe round trips.
#define _GNU_SOURCE
#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static uint64_t now(clockid_t id) {
    struct timespec t;
    assert(clock_gettime(id, &t) == 0);
    return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

int main(int argc, char **argv) {
    assert(argc == 3);
    unsigned regions = (unsigned)atoi(argv[1]), rounds = (unsigned)atoi(argv[2]);
    assert(regions && regions <= 8192 && rounds);
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    unsigned char *p = mmap(NULL, regions * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(p != MAP_FAILED);
    for (unsigned j = 0; j < regions; ++j) {
        p[j * page] = (unsigned char)j;
        if (j & 1) assert(mprotect(p + page * j, page, PROT_READ) == 0);
    }
    int fds[2];
    assert(pipe(fds) == 0);
    uint64_t start = now(CLOCK_MONOTONIC), cpu = now(CLOCK_THREAD_CPUTIME_ID);
    for (unsigned i = 0; i < rounds; ++i) {
        unsigned k = (i * 7919u) % regions;
        unsigned char value;
        assert(write(fds[1], p + k * page, 1) == 1);
        assert(read(fds[0], &value, 1) == 1 && value == (unsigned char)k);
    }
    cpu = now(CLOCK_THREAD_CPUTIME_ID) - cpu;
    printf("cpu_ns=%" PRIu64 " elapsed_ns=%" PRIu64 "\n", cpu, now(CLOCK_MONOTONIC) - start);
    assert(close(fds[0]) == 0 && close(fds[1]) == 0);
    assert(munmap(p, page * regions) == 0);
}

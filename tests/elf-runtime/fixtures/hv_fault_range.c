// Consecutive file pages on Apple HV must remain independently replaceable.
#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static void expect_fault(volatile unsigned char *p) {
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        *p = 42;
        _exit(0);
    }
    int status;
    assert(waitpid(child, &status, 0) == child);
    assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);
}

int main(int argc, char **argv) {
    size_t page = (size_t)sysconf(_SC_PAGESIZE), size = 256 * 1024;
    assert(argc == 2 && page == strtoul(argv[1], NULL, 10));
    int fd = open("/pages", O_RDONLY);
    assert(fd >= 0 && (page == 4096 || page == 16384));
    unsigned char *reserve = mmap(NULL, size * 2, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(reserve != MAP_FAILED);
    unsigned char *at = (unsigned char *)(((uintptr_t)reserve + size - 1) & ~(size - 1));
    for (unsigned pass = 0; pass < 3; ++pass) {
        size_t offset = pass == 1 ? 4096 : 0;
        if (offset % page) continue;
        volatile unsigned char *p = mmap(at, size, PROT_READ, MAP_PRIVATE | MAP_FIXED, fd, offset);
        assert(p == at);
        for (size_t i = 0; i < size; i += page)
            assert(p[i] == (unsigned char)((i + offset) / 4096));
        // Remove a whole host page from the middle, then replace a single guest page.
        assert(munmap(at + 16384, 16384) == 0);
        assert(mmap(at + 16384, 16384, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_ANONYMOUS | MAP_PRIVATE, -1, 0)
               == at + 16384);
        assert(p[16384] == 0);
        p[16384] = 73;
        assert(mprotect(at + 32768, page, PROT_READ | PROT_WRITE) == 0);
        p[32768] = 29;
        assert(p[16384] == 73 && p[32768] == 29);
        assert(p[32768 + page] == (unsigned char)((32768 + page + offset) / 4096));
        assert(mprotect(at + 32768, page, PROT_NONE) == 0);
        expect_fault(at + 32768);
        assert(mprotect(at + 32768, page, PROT_READ) == 0 && p[32768] == 29);
        assert(p[0] == offset / 4096 && p[size - page] == (size - page + offset) / 4096);
    }
    assert(munmap(reserve, size * 2) == 0);
    close(fd);
    puts("HV file faults, partial unmap, replacement and protection passed");
}

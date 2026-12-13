// Sequential anonymous faults, followed by changes inside a mapped run.
#include <assert.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static sigjmp_buf resume;
static volatile sig_atomic_t expecting;

static void fault(int sig) {
    if (!expecting) _exit(128 + sig);
    siglongjmp(resume, 1);
}

static void check_protection(unsigned char *p, size_t page) {
    struct sigaction sa = {.sa_handler = fault};
    sigemptyset(&sa.sa_mask);
    assert(!sigaction(SIGSEGV, &sa, NULL));
    assert(!mprotect(p, page, PROT_READ));
    if (!sigsetjmp(resume, 1)) {
        expecting = 1;
        *(volatile unsigned char *)p = 0;
        assert(0 && "write through stale writable leaf");
    }
    expecting = 0;
    assert(!mprotect(p, page, PROT_READ | PROT_WRITE));
}

static uint64_t now(void) {
    struct timespec t;
    assert(!clock_gettime(CLOCK_MONOTONIC, &t));
    return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

int main(void) {
    size_t page = (size_t)sysconf(_SC_PAGESIZE), size = 32u << 20;
    int flags = MAP_ANONYMOUS | MAP_PRIVATE;
    unsigned char *p = mmap(NULL, size, PROT_READ | PROT_WRITE, flags, -1, 0);
    assert(p != MAP_FAILED);
    volatile unsigned char *data = p;
    uint64_t start = now();
    for (size_t i = 0; i < size; i += page) data[i] = 1 + (i / page) % 251;
    uint64_t elapsed = now() - start;
    check_protection(p + 9 * page, page);
    for (size_t i = page * 7; i < size - page; i += 131072) {
        assert(!mprotect(p + i, page, PROT_READ));
        assert(data[i] == 1 + (i / page) % 251);
        assert(!munmap(p + i, page));
        assert(mmap(p + i, page, PROT_READ | PROT_WRITE, flags | MAP_FIXED, -1, 0) == p + i);
        assert(data[i] == 0);
        data[i] = 1 + (i / page) % 251;
    }
    for (size_t i = 0; i < size; i += page) assert(data[i] == 1 + (i / page) % 251);
    assert(!munmap(p, size));
    printf("pages=%zu elapsed_ns=%llu\n", size / page, (unsigned long long)elapsed);
    return 0;
}

// Static AArch64 Linux guest. Timings are diagnostic, only results gate the run.
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

enum { WAIT_PRIVATE = 128, WAIT_BITSET_PRIVATE = 137 };

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "failed line %d: %s (errno %d)\n", \
                                               __LINE__, #expr, errno); return 1; } } while (0)

extern long calls(long);
extern long jumps(long);
extern long boundary(long);

// Keep each destination in a separate translation unit. The last call's
// continuation starts in another unit and cannot be addressed as op + 1.
__asm__(".text\n"
        ".p2align 12\n"
        "calls: mov x12, x30; mov x1, #0\n"
        "1: bl 2f; subs x0, x0, #1; b.ne 1b; mov x0, x1; ret x12\n"
        ".p2align 12\n"
        "2: add x1, x1, #1; ret\n"
        ".p2align 12\n"
        "jumps: mov x1, #0; adr x2, 4f\n"
        "3: br x2\n"
        ".p2align 12\n"
        "4: add x1, x1, #1; subs x0, x0, #1; b.ne 3b; mov x0, x1; ret\n"
        ".p2align 12\n"
        "boundary: mov x12, x30; mov x1, x0\n"
        "b 5f; .space 1008\n"
        "5: bl 2b; mov x0, x1; ret x12\n");

static uint64_t now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

int main(void) {
    uint32_t word = 1;
    struct timespec bad = {.tv_nsec = 1000000000};
#define WAIT(addr, op, timeout, mask) syscall(SYS_futex, addr, op, 0, timeout, 0, mask)
    CHECK(WAIT(&word, WAIT_BITSET_PRIVATE, 0, 1) == -1 && errno == EAGAIN);
    CHECK(WAIT(&word, WAIT_BITSET_PRIVATE, 0, 0) == -1 && errno == EINVAL);
    CHECK(WAIT(&word, WAIT_PRIVATE, &bad, 0) == -1 && errno == EINVAL);
    CHECK(WAIT((char *)&word + 1, WAIT_PRIVATE, 0, 0) == -1 && errno == EINVAL);
    CHECK(WAIT((void *)0, WAIT_PRIVATE, 0, 0) == -1 && errno == EFAULT);
    CHECK(boundary(41) == 42);

    // Republish different guest instructions at exactly the same PC.
    size_t len = (size_t)sysconf(_SC_PAGESIZE);
    uint32_t *code = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(code != MAP_FAILED);
    for (int v = 1; v <= 3; ++v) {
        CHECK(!mprotect(code, len, PROT_READ | PROT_WRITE));
        code[0] = 0xd2800000u | ((unsigned)v << 5); // mov x0, #v
        code[1] = 0xd65f03c0u;                     // ret
        __builtin___clear_cache((char *)code, (char *)(code + 2));
        CHECK(!mprotect(code, len, PROT_READ | PROT_EXEC));
        for (int i = 0; i < 10; ++i) CHECK(((long (*)(void))code)() == v);
    }
    CHECK(!munmap(code, len));

    enum { waits = 40000, loops = 2000000 };
    CHECK(calls(100) == 100 && jumps(100) == 100);
    uint64_t start = now();
    for (int i = 0; i < waits; ++i) CHECK(WAIT(&word, WAIT_PRIVATE, 0, 0) == -1 && errno == EAGAIN);
    uint64_t mid = now();
    CHECK(calls(loops) == loops);
    uint64_t end = now();
    CHECK(jumps(loops) == loops);
    printf("dispatch ns/iteration futex=%llu call=%llu jump=%llu\n",
           (unsigned long long)((mid - start) / waits), (unsigned long long)((end - mid) / loops),
           (unsigned long long)((now() - end) / loops));
    return 0;
}

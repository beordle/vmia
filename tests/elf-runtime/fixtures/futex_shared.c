// An anonymous shared mapping keeps its futex identity across fork. A private
// operation and the same offset in another mapping must not find the waiter.
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int wake(uint32_t *word, int op) {
    return (int)syscall(SYS_futex, word, op, 1, NULL, NULL, 0);
}

static int check(int fixed) {
    const size_t size = 65536;
    int flags = MAP_SHARED | MAP_ANONYMOUS;
    void *area = NULL;
    if (fixed) {
        area = mmap(NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (area == MAP_FAILED) return 1;
        flags |= MAP_FIXED;
    }
    uint32_t *a = mmap(area, size, PROT_READ | PROT_WRITE, flags, -1, 0);
    uint32_t *b = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (a == MAP_FAILED || b == MAP_FAILED) return 2;
    pid_t child = fork();
    if (child < 0) return 3;
    if (!child) {
        // Leave the word unchanged. Only an actual wake can complete the wait.
        for (int i = 0; i < 1000; ++i) {
            if (wake(a + 5, FUTEX_WAKE_PRIVATE) || wake(b + 5, FUTEX_WAKE) || wake(a + 4, FUTEX_WAKE))
                _exit(4);
            int n = wake(a + 5, FUTEX_WAKE);
            if (n == 1) _exit(0);
            if (n < 0) _exit(5);
            usleep(1000);
        }
        _exit(6);
    }
    const struct timespec limit = {.tv_sec = 3};
    long result;
    do { result = syscall(SYS_futex, a + 5, FUTEX_WAIT, 0, &limit, NULL, 0); }
    while (result < 0 && errno == EINTR);
    int status;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status)) return 7;
    if (WEXITSTATUS(status)) return WEXITSTATUS(status);
    if (result != 0) return 8;
    if (munmap(a, size) || munmap(b, size)) return 9;
    return 0;
}

// Keep all children alive until the last fork. This forces HV to use
// more than six process slots even when the first child runs immediately.
static int check_group(void) {
    enum { CHILDREN = 8 };
    pid_t children[CHILDREN];
    _Atomic uint32_t *gate = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                                  MAP_ANONYMOUS | MAP_SHARED, -1, 0);
    if (gate == MAP_FAILED) return 10;
    atomic_init(gate, 0);
    int count = 0;
    for (; count < CHILDREN; ++count) {
        children[count] = fork();
        if (children[count] < 0) break;
        if (!children[count]) {
            const struct timespec limit = {.tv_sec = 5};
            while (!atomic_load(gate)) {
                if (syscall(SYS_futex, gate, FUTEX_WAIT, 0, &limit, NULL, 0) < 0 &&
                    errno != EINTR && errno != EAGAIN) _exit(100);
            }
            _exit(count + 1);
        }
    }
    atomic_store(gate, 1);
    int result = count == CHILDREN ? 0 : 11;
    if (syscall(SYS_futex, gate, FUTEX_WAKE, CHILDREN, NULL, NULL, 0) < 0) result = 12;
    for (int i = 0; i < count; ++i) {
        int status;
        pid_t pid;
        do { pid = waitpid(children[i], &status, 0); } while (pid < 0 && errno == EINTR);
        if (pid != children[i] || !WIFEXITED(status) || WEXITSTATUS(status) != i + 1) result = 13;
    }
    if (munmap(gate, 4096)) return 14;
    return result;
}

int main(void) {
    int result = check(0);
    if (!result) result = check(1);
    if (!result) result = check_group();
    if (result) fprintf(stderr, "shared futex failed at step %d\n", result);
    else puts("shared futex across fork OK");
    return result;
}

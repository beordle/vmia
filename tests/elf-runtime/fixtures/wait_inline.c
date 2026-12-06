#define _GNU_SOURCE
#ifdef NDEBUG
#error "This fixture requires assertions"
#endif
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

enum { STACK_SIZE = 64 * 1024, INLINE_STATUS = 19, HOST_STATUS = 29 };

static int inline_exit(void *arg) {
    (void)arg;
    return INLINE_STATUS;
}

static pid_t make_inline(void *stack) {
    pid_t child = clone(inline_exit, (char *)stack + STACK_SIZE, CLONE_VM | CLONE_VFORK | CLONE_FS | SIGCHLD, NULL);
    if (child < 0) perror("clone with CLONE_FS");
    assert(child > 0);
    return child;
}

static pid_t wait_pid(pid_t pid, int *status, int options) {
    pid_t child;
    do child = waitpid(pid, status, options); while (child < 0 && errno == EINTR);
    return child;
}

static void expect_status(int status, int code) {
    assert(WIFEXITED(status) && WEXITSTATUS(status) == code);
}

static pid_t blocked_fork(int ends[2]) {
    assert(pipe(ends) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        char byte;
        assert(close(ends[1]) == 0);
        assert(read(ends[0], &byte, 1) == 1 && byte == 'x');
        _exit(HOST_STATUS);
    }
    assert(close(ends[0]) == 0);
    return child;
}

static void release_fork(int fd) {
    assert(write(fd, "x", 1) == 1 && close(fd) == 0);
}

static void mixed_nonblocking(void *stack) {
    int gate[2];
    pid_t native = blocked_fork(gate);
    pid_t local = make_inline(stack);
    siginfo_t info;
    // Linux can return from clone before the child's exit status is published.
    assert(waitid(P_PID, (id_t)local, &info, WEXITED | WNOWAIT) == 0);
    assert(info.si_pid == local && info.si_status == INLINE_STATUS);
    int flags = WEXITED | WNOWAIT | WNOHANG;
    assert(waitid(P_ALL, 0, &info, flags) == 0);
    if (info.si_pid != local) fprintf(stderr, "waitid(P_ALL) returned PID %d, expected %d\n", info.si_pid, local);
    assert(info.si_pid == local && info.si_code == CLD_EXITED && info.si_status == INLINE_STATUS);
    assert(waitid(P_PGID, 0, &info, flags) == 0);
    assert(info.si_pid == local && info.si_status == INLINE_STATUS);
    int status;
    assert(wait_pid(0, &status, WNOHANG) == local);
    expect_status(status, INLINE_STATUS);
    assert(wait_pid(local, &status, WNOHANG) == -1 && errno == ECHILD);

    struct rusage usage, unchanged;
    memset(&usage, 0x5a, sizeof(usage));
    unchanged = usage;
    memset(&info, 0x5a, sizeof(info));
    assert(syscall(SYS_waitid, P_ALL, 0, &info, flags, &usage) == 0);
    assert(info.si_pid == 0 && info.si_signo == 0);
    assert(!memcmp(&usage, &unchanged, sizeof(usage)));
    release_fork(gate[1]);
    assert(wait_pid(-1, &status, 0) == native);
    expect_status(status, HOST_STATUS);
    assert(wait_pid(-1, &status, WNOHANG) == -1 && errno == ECHILD);
}

typedef struct {
    int ready[2];
    int status;
    pid_t child;
} Waiter;

static void *wait_any(void *arg) {
    Waiter *waiter = arg;
    assert(write(waiter->ready[1], "r", 1) == 1);
    waiter->child = wait_pid(-1, &waiter->status, 0);
    return NULL;
}

static void mixed_blocking(void *stack) {
    int gate[2];
    pid_t native = blocked_fork(gate);
    Waiter waiter;
    assert(pipe(waiter.ready) == 0);
    pthread_t thread;
    assert(pthread_create(&thread, NULL, wait_any, &waiter) == 0);
    char byte;
    assert(read(waiter.ready[0], &byte, 1) == 1 && byte == 'r');
    // Give the waiter a scheduling opportunity while the native child is still blocked.
    usleep(20000);
    pid_t local = make_inline(stack);
    assert(pthread_join(thread, NULL) == 0 && waiter.child == local);
    expect_status(waiter.status, INLINE_STATUS);
    release_fork(gate[1]);
    int status;
    assert(wait_pid(native, &status, 0) == native);
    expect_status(status, HOST_STATUS);
    assert(close(waiter.ready[0]) == 0 && close(waiter.ready[1]) == 0);
}

int main(void) {
    void *stack = mmap(NULL, STACK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(stack != MAP_FAILED);
    mixed_nonblocking(stack);
    mixed_blocking(stack);
    assert(munmap(stack, STACK_SIZE) == 0);
    puts("wait selects inline and host children, preserves WNOWAIT, and wakes mixed waiters");
    return 0;
}

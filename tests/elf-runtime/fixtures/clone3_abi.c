#define _GNU_SOURCE
#ifdef NDEBUG
#error "This fixture requires assertions"
#endif
#include <assert.h>
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

enum { CLONE_PARENT_SETTID_ = 0x100000, CLONE_CHILD_SETTID_ = 0x1000000 };
typedef struct {
    uint64_t flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls;
    uint64_t set_tid, set_tid_size, cgroup, extension;
} Clone3Args;

static void check_fork(size_t size) {
    volatile int parent_tid = 0, child_tid = 0;
    Clone3Args args = {
        .flags = CLONE_PARENT_SETTID_ | CLONE_CHILD_SETTID_,
        .exit_signal = SIGCHLD,
        .parent_tid = (uintptr_t)&parent_tid,
        .child_tid = (uintptr_t)&child_tid,
    };
    long pid = syscall(SYS_clone3, &args, size);
    if (pid < 0) perror("clone3");
    assert(pid >= 0);
    if (!pid) _exit(child_tid == getpid() && parent_tid == 0 ? 29 : 1);
    assert(parent_tid == pid && child_tid == 0);
    int status;
    assert(waitpid((pid_t)pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 29);
}

static void check_error(const Clone3Args *args, size_t size, int expected) {
    long result = syscall(SYS_clone3, args, size);
    if (result != -1 || errno != expected)
        fprintf(stderr, "clone3(size=%zu) returned %ld, errno %d, expected %d\n", size, result, errno, expected);
    assert(result == -1 && errno == expected);
}

int main(void) {
    check_fork(64);
    check_fork(80);
    check_fork(88);
    check_fork(sizeof(Clone3Args));
    Clone3Args args = {.exit_signal = SIGCHLD};
    check_error(&args, 63, EINVAL);
    check_error(NULL, (size_t)sysconf(_SC_PAGESIZE) + 1, E2BIG);
    check_error(NULL, 88, EFAULT);
    args.extension = 1;
    check_error(&args, sizeof(args), E2BIG);
    args.flags = UINT64_C(1) << 63;
    check_error(&args, 88, EINVAL);
    args.flags = 0;
    args.stack_size = 4096;
    check_error(&args, 88, EINVAL);
    args.stack = UINT64_MAX - 2047;
    check_error(&args, 88, EINVAL);
    puts("clone3 accepts versioned arguments, writes fork tids, and checks its ABI");
    return 0;
}

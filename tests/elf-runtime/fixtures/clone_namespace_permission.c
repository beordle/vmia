#define _GNU_SOURCE
#ifdef NDEBUG
#error "This fixture requires assertions"
#endif
#include <assert.h>
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

typedef struct {
    uint64_t flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls;
    uint64_t set_tid, set_tid_size, cgroup;
} Clone3Args;

static void drop_sys_admin(void) {
    enum { CAP_SYS_ADMIN_BIT = 1u << 21 };
    struct { uint32_t version; int32_t pid; } header = {.version = 0x20080522};
    struct { uint32_t effective, permitted, inheritable; } capabilities[2];
    assert(syscall(SYS_capget, &header, capabilities) == 0);
    capabilities[0].effective &= ~CAP_SYS_ADMIN_BIT;
    assert(syscall(SYS_capset, &header, capabilities) == 0);
    assert(syscall(SYS_capget, &header, capabilities) == 0);
    assert(!(capabilities[0].effective & CAP_SYS_ADMIN_BIT));
}

static void expect_error(long result, unsigned flags, const char *call, int expected) {
    int error = errno;
    if (result == 0) _exit(1);
    if (result > 0) waitpid((pid_t)result, NULL, 0);
    if (result != -1 || error != expected)
        fprintf(stderr, "%s(flags=%#x) returned %ld, errno %d, expected %d\n",
                call, flags, result, error, expected);
    assert(result == -1 && error == expected);
}

static void check_rejected(unsigned flags, int expected) {
    int32_t child_tid_in_parent = -1;
    unsigned with_tid = CLONE_PARENT_SETTID | flags;
    Clone3Args args = {.flags = with_tid, .exit_signal = SIGCHLD, .parent_tid = (uintptr_t)&child_tid_in_parent};
    expect_error(syscall(SYS_clone3, &args, sizeof(args)), flags, "clone3", expected);
    assert(child_tid_in_parent == -1);
    expect_error(syscall(SYS_clone, with_tid | SIGCHLD, 0, &child_tid_in_parent, 0, 0), flags, "clone", expected);
    assert(child_tid_in_parent == -1);
}

int main(void) {
    drop_sys_admin();
    const unsigned namespaces[] = {CLONE_NEWNS, CLONE_NEWCGROUP, CLONE_NEWUTS,
                                   CLONE_NEWIPC, CLONE_NEWPID, CLONE_NEWNET};
    for (size_t i = 0; i < sizeof(namespaces) / sizeof(*namespaces); ++i)
        check_rejected(namespaces[i], EPERM);
    check_rejected(CLONE_NEWNS | CLONE_VM | CLONE_VFORK | CLONE_FS, EINVAL);
    assert(waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD);
    puts("clone and clone3 check namespace permissions before creating a child");
    return 0;
}

#define _GNU_SOURCE
#ifdef NDEBUG
#error "This fixture requires assertions"
#endif
#include <asm/prctl.h>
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
} Clone3Args;

static void expect_rejected(long result) {
    int error = errno;
    if (!result) _exit(97);
    if (result > 0) assert(waitpid((pid_t)result, NULL, 0) == result);
    assert(result == -1 && error == EPERM);
    assert(waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD);
}

int main(void) {
    const uint64_t invalid = UINT64_C(1) << 63;
    expect_rejected(syscall(SYS_clone, SIGCHLD | CLONE_SETTLS, 0, 0, 0, invalid));

    Clone3Args request = {.flags = CLONE_SETTLS, .exit_signal = SIGCHLD, .tls = invalid};
    expect_rejected(syscall(SYS_clone3, &request, sizeof(request)));

    assert(syscall(SYS_arch_prctl, ARCH_GET_FS, &request.tls) == 0);
    pid_t child = (pid_t)syscall(SYS_clone3, &request, sizeof(request));
    assert(child >= 0);
    if (!child) {
        uint64_t base;
        assert(syscall(SYS_arch_prctl, ARCH_GET_FS, &base) == 0 && base == request.tls);
        _exit(0);
    }
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    puts("x86-64 clone and clone3 reject invalid TLS before creating a child");
    return 0;
}

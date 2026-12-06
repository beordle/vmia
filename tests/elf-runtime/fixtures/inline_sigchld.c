#define _GNU_SOURCE
#ifdef NDEBUG
#error "This fixture requires assertions"
#endif
#include <assert.h>
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

enum { STACK_SIZE = 64 * 1024, EXIT_CODE = 29 };

static volatile sig_atomic_t delivered, child_pid, child_code, child_status;

static void on_exit(int signal, siginfo_t *info, void *context) {
    (void)signal;
    (void)context;
    child_pid = info->si_pid;
    child_code = info->si_code;
    child_status = info->si_status;
    ++delivered;
}

static int inline_exit(void *unused) {
    (void)unused;
    // The parent still has SIGCHLD blocked while this thread runs the child.
    sigset_t set;
    assert(sigemptyset(&set) == 0 && sigaddset(&set, SIGCHLD) == 0);
    assert(sigprocmask(SIG_UNBLOCK, &set, NULL) == 0);
    return EXIT_CODE;
}

static pid_t start_inline(void *stack) {
    pid_t pid = clone(inline_exit, (char *)stack + STACK_SIZE, CLONE_VM | CLONE_VFORK | CLONE_FS | SIGCHLD, NULL);
    if (pid < 0) perror("clone with CLONE_FS");
    assert(pid > 0);
    return pid;
}

static void check_wait(pid_t pid) {
    int status;
    pid_t reaped;
    do reaped = waitpid(pid, &status, 0); while (reaped < 0 && errno == EINTR);
    assert(reaped == pid && WIFEXITED(status) && WEXITSTATUS(status) == EXIT_CODE);
}

static void check_notice(pid_t pid, const sigset_t *set, int inline_child) {
    siginfo_t info;
    struct timespec timeout = {1, 0};
    int signal;
    do signal = sigtimedwait(set, &info, &timeout); while (signal < 0 && errno == EINTR);
    if (signal < 0) perror("sigtimedwait(SIGCHLD)");
    assert(signal == SIGCHLD && info.si_pid == pid && info.si_code == CLD_EXITED && info.si_status == EXIT_CODE);
    if (inline_child) assert(info.si_uid == getuid());
}

int main(void) {
    void *stack = mmap(NULL, STACK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(stack != MAP_FAILED);
    sigset_t set, original;
    assert(sigemptyset(&set) == 0 && sigaddset(&set, SIGCHLD) == 0);
    assert(sigprocmask(SIG_BLOCK, &set, &original) == 0);
    pid_t inline_pid = start_inline(stack);
    check_notice(inline_pid, &set, 1);
    check_wait(inline_pid);

    // Native children continue to report through the host.
    pid_t native = fork();
    assert(native >= 0);
    if (!native) _exit(EXIT_CODE);
    check_notice(native, &set, 0);
    check_wait(native);
    struct timespec now = {0};
    assert(sigtimedwait(&set, NULL, &now) == -1 && errno == EAGAIN);

    struct sigaction action = {.sa_sigaction = on_exit, .sa_flags = SA_SIGINFO | SA_NOCLDWAIT};
    assert(sigemptyset(&action.sa_mask) == 0 && sigaction(SIGCHLD, &action, NULL) == 0);
    inline_pid = start_inline(stack);
    assert(sigprocmask(SIG_UNBLOCK, &set, NULL) == 0);
    for (int i = 0; !delivered && i < 500; ++i) usleep(2000);
    assert(delivered == 1 && child_pid == inline_pid && child_code == CLD_EXITED && child_status == EXIT_CODE);
    assert(waitpid(inline_pid, NULL, 0) == -1 && errno == ECHILD);
    assert(sigprocmask(SIG_SETMASK, &original, NULL) == 0 && munmap(stack, STACK_SIZE) == 0);
    puts("inline exits report SIGCHLD status and respect the parent's mask and SA_NOCLDWAIT");
    return 0;
}

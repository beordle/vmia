#define _GNU_SOURCE
#ifdef NDEBUG
#error "This fixture requires assertions"
#endif
#include <assert.h>
#include <sched.h>
#include <signal.h>
#include <stdalign.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define CLEAR_SIGHAND (UINT64_C(1) << 32)
#define STRINGIFY_(value) #value
#define STRINGIFY(value) STRINGIFY_(value)

typedef struct {
    uint64_t flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls;
    uint64_t set_tid, set_tid_size, cgroup;
} Clone3Args;

static alignas(16) char inline_stack[64 * 1024];
static alignas(16) char alternate_stack[64 * 1024];

static void caught(int signal) { (void)signal; }

static void install(int signal, void (*handler)(int), int flags) {
    struct sigaction action = {.sa_handler = handler, .sa_flags = flags};
    assert(sigemptyset(&action.sa_mask) == 0);
    assert(sigaddset(&action.sa_mask, SIGTERM) == 0);
    assert(sigaction(signal, &action, NULL) == 0);
}

static void check_action(int signal, void (*handler)(int), int inherited_flags) {
    struct sigaction action;
    assert(sigaction(signal, NULL, &action) == 0);
    assert(action.sa_handler == handler);
    assert((action.sa_flags & (SA_RESTART | SA_NODEFER | SA_NOCLDWAIT | SA_NOCLDSTOP)) == inherited_flags);
    assert(sigismember(&action.sa_mask, SIGTERM) == !!inherited_flags);
}

static void check_thread_state(void) {
    sigset_t mask;
    assert(sigprocmask(SIG_SETMASK, NULL, &mask) == 0);
    assert(sigismember(&mask, SIGQUIT) == 1);
    stack_t stack;
    assert(sigaltstack(NULL, &stack) == 0);
    assert(stack.ss_flags == 0 && stack.ss_sp == alternate_stack && stack.ss_size == sizeof(alternate_stack));
}

static void check_child_actions(void) {
    check_action(SIGUSR1, SIG_DFL, 0);
    check_action(SIGUSR2, SIG_IGN, 0);
    check_action(SIGCHLD, SIG_DFL, 0);
    check_thread_state();
}

__attribute__((used)) static void check_inline_child(void) {
    check_child_actions();
    _exit(27);
}

// A vfork child is running on the new stack when the syscall returns. Enter
// its function directly while the parent returns on the original stack.
__attribute__((naked)) static long clone3_vfork(const Clone3Args *args, size_t size) {
#if defined(__x86_64__)
    __asm__("mov $" STRINGIFY(SYS_clone3) ", %eax\n"
            "syscall\n"
            "test %rax, %rax\n"
            "jnz 1f\n"
            "call check_inline_child\n"
            "ud2\n"
            "1: ret");
#elif defined(__aarch64__)
    __asm__("mov x8, #" STRINGIFY(SYS_clone3) "\n"
            "svc #0\n"
            "cbnz x0, 1f\n"
            "bl check_inline_child\n"
            "brk #0\n"
            "1: ret");
#else
#error "Add a clone3 trampoline for this guest ISA"
#endif
}

static void expect_exit(pid_t child, int code) {
    int status;
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == code);
}

static void check_fork(void) {
    int ready[2];
    assert(pipe(ready) == 0);
    install(SIGCHLD, caught, SA_NOCLDWAIT | SA_NOCLDSTOP);
    Clone3Args args = {.flags = CLEAR_SIGHAND, .exit_signal = SIGCHLD};
    long child = syscall(SYS_clone3, &args, sizeof(args));
    if (child < 0) perror("clone3(CLONE_CLEAR_SIGHAND)");
    assert(child >= 0);
    if (!child) {
        close(ready[1]);
        check_child_actions();
        // The child must be able to wait for its own child without changing its disposition.
        pid_t grandchild = fork();
        assert(grandchild >= 0);
        if (!grandchild) _exit(23);
        expect_exit(grandchild, 23);
        char byte;
        assert(read(ready[0], &byte, 1) == 1);
        _exit(29);
    }
    check_action(SIGCHLD, caught, SA_NOCLDWAIT | SA_NOCLDSTOP);
    assert(signal(SIGCHLD, SIG_DFL) == caught);
    // Restore the parent's wait policy before allowing its child to exit.
    assert(write(ready[1], "x", 1) == 1);
    expect_exit((pid_t)child, 29);
    assert(close(ready[0]) == 0 && close(ready[1]) == 0);
}

int main(void) {
    install(SIGUSR1, caught, SA_RESTART);
    install(SIGUSR2, SIG_IGN, SA_NODEFER);
    sigset_t mask;
    assert(sigemptyset(&mask) == 0 && sigaddset(&mask, SIGQUIT) == 0);
    assert(sigprocmask(SIG_SETMASK, &mask, NULL) == 0);
    stack_t stack = {.ss_sp = alternate_stack, .ss_size = sizeof(alternate_stack)};
    assert(sigaltstack(&stack, NULL) == 0);

    check_fork();
    Clone3Args args = {.flags = CLEAR_SIGHAND | CLONE_VM | CLONE_VFORK, .exit_signal = SIGCHLD,
                       .stack = (uintptr_t)inline_stack, .stack_size = sizeof(inline_stack)};
    long child = clone3_vfork(&args, sizeof(args));
    if (child < 0) fprintf(stderr, "clone3 vfork returned %ld\n", child);
    assert(child > 0);
    expect_exit((pid_t)child, 27);

    check_action(SIGUSR1, caught, SA_RESTART);
    check_action(SIGUSR2, SIG_IGN, SA_NODEFER);
    check_thread_state();
    puts("clone3 clears child signal actions and preserves SIG_IGN, the thread mask, and the alternate stack");
    return 0;
}

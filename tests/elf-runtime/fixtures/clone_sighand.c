#define _GNU_SOURCE
#ifdef NDEBUG
#error "This fixture requires assertions"
#endif
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

enum { STACK_SIZE = 64 * 1024 };

static volatile sig_atomic_t signal_count;

static void handler(int signal) { (void)signal; }
static void count_signal(int signal) { (void)signal; ++signal_count; }

static void set_handler(int signal, void (*callback)(int), int flags) {
    struct sigaction action = {.sa_handler = callback, .sa_flags = flags};
    sigemptyset(&action.sa_mask);
    assert(sigaction(signal, &action, NULL) == 0);
}

static void (*disposition(int signal))(int) {
    struct sigaction action;
    assert(sigaction(signal, NULL, &action) == 0);
    return action.sa_handler;
}

static int pending(int signal) {
    sigset_t signals;
    assert(sigpending(&signals) == 0);
    return sigismember(&signals, signal);
}

static int blocked(int signal) {
    sigset_t signals;
    assert(sigprocmask(SIG_SETMASK, NULL, &signals) == 0);
    return sigismember(&signals, signal);
}

static void send_to_self(int signal) {
    assert(syscall(SYS_kill, syscall(SYS_getpid), signal) == 0);
}

static int change_actions(void *argument) {
    const pid_t *parent = argument;
    assert(syscall(SYS_getpid) != *parent);
    assert(disposition(SIGUSR1) == handler && blocked(SIGUSR1));
    assert(!pending(SIGUSR1));
    set_handler(SIGUSR1, count_signal, 0);
    set_handler(SIGUSR2, count_signal, SA_RESETHAND);
    send_to_self(SIGUSR2);
    assert(signal_count == 1 && disposition(SIGUSR2) == SIG_DFL);
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGTERM);
    assert(sigprocmask(SIG_BLOCK, &set, NULL) == 0);
    send_to_self(SIGTERM);
    assert(pending(SIGTERM));
    return 19;
}

static int exec_child(void *argument) {
    (void)argument;
    assert(disposition(SIGUSR1) == count_signal);
    set_handler(SIGUSR1, handler, 0);
    set_handler(SIGUSR2, SIG_IGN, 0);
    execl("/proc/self/exe", "clone_sighand", "exec-child", NULL);
    perror("exec shared-dispositions child");
    return 99;
}

static void run_child(void *stack, int (*entry)(void *), void *argument, int expected) {
    int flags = CLONE_VM | CLONE_VFORK | CLONE_SIGHAND | SIGCHLD;
    pid_t child = clone(entry, (char *)stack + STACK_SIZE, flags, argument);
    if (child < 0) perror("clone with CLONE_SIGHAND");
    assert(child > 0);
    int status;
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == expected);
}

typedef struct {
    int changed[2];
    int checked[2];
} SiblingGates;

static void *check_while_child_runs(void *argument) {
    SiblingGates *gates = argument;
    char byte;
    assert(read(gates->changed[0], &byte, 1) == 1);
    assert(disposition(SIGUSR1) == count_signal);

    pid_t copy = fork();
    assert(copy >= 0);
    if (!copy) {
        assert(disposition(SIGUSR1) == count_signal);
        set_handler(SIGUSR1, SIG_IGN, 0);
        _exit(0);
    }
    int status;
    assert(waitpid(copy, &status, 0) == copy && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(disposition(SIGUSR1) == count_signal);
    set_handler(SIGUSR1, handler, 0);
    assert(write(gates->checked[1], "x", 1) == 1);
    return NULL;
}

static int share_with_sibling(void *argument) {
    SiblingGates *gates = argument;
    char byte;
    set_handler(SIGUSR1, count_signal, 0);
    assert(write(gates->changed[1], "x", 1) == 1);
    assert(read(gates->checked[0], &byte, 1) == 1);
    assert(disposition(SIGUSR1) == handler);
    return 29;
}

static void check_sibling(void *stack) {
    SiblingGates gates;
    pthread_t sibling;
    assert(pipe(gates.changed) == 0 && pipe(gates.checked) == 0);
    assert(pthread_create(&sibling, NULL, check_while_child_runs, &gates) == 0);
    run_child(stack, share_with_sibling, &gates, 29);
    assert(pthread_join(sibling, NULL) == 0);
    assert(close(gates.changed[0]) == 0 && close(gates.changed[1]) == 0);
    assert(close(gates.checked[0]) == 0 && close(gates.checked[1]) == 0);
}

int main(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "exec-child") == 0) {
        assert(disposition(SIGUSR1) == SIG_DFL && disposition(SIGUSR2) == SIG_IGN);
        return 23;
    }
    assert(argc == 1);
    void *stack = mmap(NULL, STACK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(stack != MAP_FAILED);
    set_handler(SIGUSR1, handler, 0);
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    assert(sigprocmask(SIG_BLOCK, &set, NULL) == 0);
    send_to_self(SIGUSR1);
    assert(pending(SIGUSR1));
    pid_t parent = getpid();
    run_child(stack, change_actions, &parent, 19);
    assert(pending(SIGUSR1) && disposition(SIGUSR1) == count_signal);
    assert(!blocked(SIGTERM) && !pending(SIGTERM) && disposition(SIGUSR2) == SIG_DFL);
    assert(sigprocmask(SIG_UNBLOCK, &set, NULL) == 0);
    assert(signal_count == 2);
    run_child(stack, exec_child, NULL, 23);
    assert(disposition(SIGUSR1) == handler && disposition(SIGUSR2) == SIG_IGN);
    check_sibling(stack);
    assert(munmap(stack, STACK_SIZE) == 0);
    puts("CLONE_SIGHAND shares dispositions while masks, pending signals and exec remain process-specific");
    return 0;
}

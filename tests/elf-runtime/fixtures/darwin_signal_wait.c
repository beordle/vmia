// A caught SIGCHLD can arrive in translated code or at wait4 return. Neither
// path may lose the interrupted registers or stall concurrent memory mappings.
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/wait.h>
#include <sys/ucontext.h>
#include <unistd.h>

static volatile sig_atomic_t received, invalid;
static unsigned char alternate[65536];
static atomic_int started, done;

static void caught(int sig, siginfo_t *info, void *opaque) {
    ucontext_t *context = opaque;
    unsigned char local;
    if (!info || info->si_signo != sig || !context || !context->uc_mcontext ||
        context->uc_mcsize != sizeof(*context->uc_mcontext) ||
        (uintptr_t)&local - (uintptr_t)alternate >= sizeof(alternate) ||
        sigismember(&context->uc_sigmask, sig))
        invalid = 1;
    received = sig;
}

static int wait_child(pid_t child) {
    int status = 0;
    pid_t pid;
    do { pid = waitpid(child, &status, 0); } while (pid < 0 && errno == EINTR);
    return pid != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0;
}

static int signals(void) {
    stack_t stack = {.ss_sp = alternate, .ss_size = sizeof(alternate)};
    struct sigaction action = {.sa_sigaction = caught, .sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART};
    sigemptyset(&action.sa_mask);
    if (sigaltstack(&stack, NULL) || sigaction(SIGCHLD, &action, NULL) || sigaction(SIGUSR1, &action, NULL))
        return 1;
    pid_t child = fork();
    if (child < 0) return 2;
    if (!child) {
        usleep(8000);
        _exit(0);
    }
    // Stay in guest code until the child relay has a chance to interrupt it.
    for (volatile unsigned i = 0; i < 180000000 && !received; ++i) {}
    if (wait_child(child) || received != SIGCHLD || invalid) return 3;

    // A signal posted while masked must run on unmask and restore the old mask.
    sigset_t mask, old, current;
    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR1);
    received = 0;
    if (sigprocmask(SIG_BLOCK, &mask, &old) || kill(getpid(), SIGUSR1) || received) return 4;
    if (sigprocmask(SIG_SETMASK, &old, NULL) || received != SIGUSR1 || invalid) return 5;
    if (sigprocmask(SIG_BLOCK, NULL, &current) || sigismember(&current, SIGUSR1)) return 6;
    return 0;
}

// zsh blocks SIGCHLD outside the wait. Restoring that mask before delivery
// makes the next wait see the same pending signal and return EINTR forever.
static void count_signal(int sig) {
    if (sig == SIGUSR1) ++received;
}

static int masked_wait(int use_select) {
    struct sigaction action = {.sa_handler = count_signal};
    sigset_t blocked, temporary, current;
    sigemptyset(&action.sa_mask);
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGUSR1);
    if (sigaction(SIGUSR1, &action, NULL) || sigprocmask(SIG_BLOCK, &blocked, &temporary)) return 21;
    sigdelset(&temporary, SIGUSR1);
    for (int i = 1; i <= 3; ++i) {
        if (kill(getpid(), SIGUSR1) || received != i - 1) return 22;
        struct timespec timeout = {.tv_nsec = 100000000};
        int result = use_select ? pselect(0, NULL, NULL, NULL, &timeout, &temporary) : sigsuspend(&temporary);
        if (result != -1 || errno != EINTR || received != i) return 23;
        if (sigprocmask(SIG_BLOCK, NULL, &current) || !sigismember(&current, SIGUSR1)) return 24;
    }
    // A timeout has no signal frame to restore the old mask.
    struct timespec zero = {0};
    if (use_select && (pselect(0, NULL, NULL, NULL, &zero, &temporary) ||
                       sigprocmask(SIG_BLOCK, NULL, &current) || !sigismember(&current, SIGUSR1))) return 25;
    return 0;
}

static void notify(int sig) { (void)sig; }

// A new image must never jump to a caught handler from the previous image.
static int check_actions(int child) {
    struct sigaction action;
    stack_t stack;
    if (sigaction(SIGUSR1, NULL, &action) || action.sa_handler != (child ? SIG_DFL : notify)) return 15;
    if (sigaction(SIGUSR2, NULL, &action) || action.sa_handler != SIG_IGN) return 16;
    if (sigaltstack(NULL, &stack) || !!(stack.ss_flags & SS_DISABLE) != child) return 17;
    return 0;
}

static int spawn(char *path) {
    extern char **environ;
    stack_t stack = {.ss_sp = alternate, .ss_size = sizeof(alternate)};
    struct sigaction action = {.sa_handler = notify};
    sigemptyset(&action.sa_mask);
    if (sigaltstack(&stack, NULL) || sigaction(SIGUSR1, &action, NULL)) return 18;
    action.sa_handler = SIG_IGN;
    if (sigaction(SIGUSR2, &action, NULL)) return 19;
    char *args[] = {path, "check", NULL};
    pid_t child;
    if (posix_spawn(&child, path, NULL, NULL, args, environ) || wait_child(child)) return 20;
    return check_actions(0);
}

static void *map_pages(void *arg) {
    (void)arg;
    for (int first = 1; !atomic_load(&done); first = 0) {
        void *p = mmap(NULL, 16384, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
        if (p == MAP_FAILED) _exit(7);
        *(volatile char *)p = 1;
        if (munmap(p, 16384)) _exit(8);
        if (first) atomic_fetch_add(&started, 1);
    }
    return NULL;
}

static int mappings(void) {
    enum { THREADS = 4 };
    struct sigaction action = {.sa_handler = notify, .sa_flags = SA_RESTART};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGCHLD, &action, NULL)) return 9;
    pthread_t workers[THREADS];
    for (int i = 0; i < THREADS; ++i)
        if (pthread_create(&workers[i], NULL, map_pages, NULL)) return 10;
    while (atomic_load(&started) != THREADS) usleep(1000);
    for (int i = 0; i < 12; ++i) {
        pid_t child = fork();
        if (child < 0) return 11;
        if (!child) {
            usleep(8000);
            _exit(0);
        }
        if (wait_child(child)) return 12;
    }
    atomic_store(&done, 1);
    for (int i = 0; i < THREADS; ++i)
        if (pthread_join(workers[i], NULL)) return 13;
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 2) return 14;
    int result;
    if (!strcmp(argv[1], "signals")) result = signals();
    else if (!strcmp(argv[1], "mappings")) result = mappings();
    else if (!strcmp(argv[1], "spawn")) result = spawn(argv[0]);
    else if (!strcmp(argv[1], "check")) result = check_actions(1);
    else if (!strcmp(argv[1], "sigsuspend")) result = masked_wait(0);
    else if (!strcmp(argv[1], "pselect")) result = masked_wait(1);
    else return 14;
    if (result) fprintf(stderr, "%s failed at step %d\n", argv[1], result);
    return result;
}

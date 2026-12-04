#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

struct target { atomic_int tid; int receives, passed; };
static atomic_int start, finished, futex_word;
static _Thread_local volatile sig_atomic_t caught;

static int send(int tgid, int tid, int signal) {
    return (int)syscall(SYS_tgkill, tgid, tid, signal);
}

static void receive(int signal) {
    if (signal == SIGUSR1) caught = 1;
#ifdef __aarch64__
    __asm__ volatile("mov x18, #4321" : : : "x18");
#endif
}

#ifdef __aarch64__
extern unsigned long spin_with_x18(const volatile sig_atomic_t *flag);
__asm__(".pushsection .text\n"
        ".p2align 2\n"
        ".global spin_with_x18\n"
        ".type spin_with_x18,%function\n"
        "spin_with_x18:\n"
        "mov x18, #12345\n"
        "1: ldr w9, [x0]\n"
        "cbz w9, 1b\n"
        "mov x0, x18\n"
        "ret\n"
        ".size spin_with_x18, . - spin_with_x18\n"
        ".popsection\n");
#elif defined(__x86_64__)
static _Thread_local unsigned char alternate_stack[32768];

// An asynchronous kick must not write a host exception frame over memory below this stack.
// Keep the canary below the translator's temporary slots and use a separate guest signal stack.
extern int spin_with_stack_guard(const volatile sig_atomic_t *flag, atomic_int *ready, int tid);
__asm__(".pushsection .text\n"
        ".global spin_with_stack_guard\n"
        ".type spin_with_stack_guard,@function\n"
        "spin_with_stack_guard:\n"
        "movabs $0x2c847d63a519f0eb, %r8\n"
        "lea -4096(%rsp), %rax\n"
        "lea -256(%rsp), %r9\n"
        "1: mov %r8, (%rax)\n"
        "add $8, %rax\n"
        "cmp %r9, %rax\n"
        "jne 1b\n"
        "mov %edx, (%rsi)\n"
        "2: .rept 16\n"
        "nop\n"
        ".endr\n"
        "cmpl $0, (%rdi)\n"
        "je 2b\n"
        "lea -4096(%rsp), %rax\n"
        "3: cmp %r8, (%rax)\n"
        "jne 4f\n"
        "add $8, %rax\n"
        "cmp %r9, %rax\n"
        "jne 3b\n"
        "mov $1, %eax\n"
        "ret\n"
        "4: xor %eax, %eax\n"
        "ret\n"
        ".size spin_with_stack_guard, . - spin_with_stack_guard\n"
        ".popsection\n");
#endif

static void *wait_for_pending(void *argument) {
    struct target *target = argument;
    atomic_store(&target->tid, (int)syscall(SYS_gettid));
    while (!atomic_load(&start)) sched_yield();
    sigset_t selected, pending;
    sigemptyset(&selected);
    sigaddset(&selected, SIGUSR1);
    if (sigpending(&pending) || sigismember(&pending, SIGUSR1) != target->receives) return NULL;
    const struct timespec timeout = { .tv_nsec = 5000000 }, poll = {0};
    siginfo_t info;
    // The libc wrapper can translate the kernel's SI_TKILL to SI_USER.
    const size_t kernel_sigset_size = sizeof(uint64_t);
    long result = syscall(SYS_rt_sigtimedwait, &selected, &info, &timeout, kernel_sigset_size);
    if (target->receives) {
        if (result != SIGUSR1 || info.si_signo != SIGUSR1 || info.si_code != SI_TKILL ||
            info.si_pid != getpid() || info.si_uid != getuid()) return NULL;
        result = syscall(SYS_rt_sigtimedwait, &selected, NULL, &poll, kernel_sigset_size);
    }
    target->passed = result == -1 && errno == EAGAIN;
    return NULL;
}

static int pending_test(void) {
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR1);
    if (pthread_sigmask(SIG_BLOCK, &mask, NULL)) return 1;
    struct target workers[2] = { { .receives = 1 }, { .receives = 0 } };
    pthread_t threads[2];
    for (unsigned i = 0; i < 2; i++) {
        if (pthread_create(&threads[i], NULL, wait_for_pending, &workers[i])) return 1;
        while (!atomic_load(&workers[i].tid)) sched_yield();
    }
    int group = getpid(), tid = atomic_load(&workers[0].tid);
    if (send(group, tid, 0) || send(INT_MAX, tid, 0) != -1 || errno != ESRCH ||
        send(group, tid, 65) != -1 || errno != EINVAL) return 2;
    if (send(group, tid, SIGUSR1) || send(group, tid, SIGUSR1)) return 3;
    atomic_store(&start, 1);
    for (unsigned i = 0; i < 2; i++) {
        if (pthread_join(threads[i], NULL) || !workers[i].passed) return 4;
    }
    // A Linux pthread may clear the libc join word just before its TID is
    // unlinked. Wait briefly for ESRCH before asserting the final state.
    for (unsigned i = 0; i < 100 && send(group, tid, 0) == 0; i++) {
        const struct timespec pause = { .tv_nsec = 1000000 };
        nanosleep(&pause, NULL);
    }
    if (send(group, tid, 0) != -1 || errno != ESRCH) return 5;
    if (sigpending(&mask) || sigismember(&mask, SIGUSR1)) return 6;
    puts("targeted pending and wait OK");
    return 0;
}

static void *wait_for_handler(void *argument) {
    struct target *target = argument;
    int tid = (int)syscall(SYS_gettid);
#ifdef __x86_64__
    if (!target->receives) {
        stack_t alternate = { .ss_sp = alternate_stack, .ss_size = sizeof(alternate_stack) };
        if (sigaltstack(&alternate, NULL)) atomic_store(&target->tid, tid);
        else target->passed = spin_with_stack_guard(&caught, &target->tid, tid);
        atomic_store(&finished, 1);
        return NULL;
    }
#endif
    atomic_store(&target->tid, tid);
    if (target->receives) {
        const struct timespec timeout = { .tv_nsec = 20000000 };
        for (unsigned i = 0; i < 100; i++) {
            long result = syscall(SYS_futex, &futex_word, FUTEX_WAIT_PRIVATE, 0, &timeout, NULL, 0);
            if (result == -1 && errno == EINTR && caught) { target->passed = 1; break; }
            if (result != -1 || errno != ETIMEDOUT) break;
        }
    } else {
#ifdef __aarch64__
        target->passed = spin_with_x18(&caught) == 12345;
#else
        while (!caught) atomic_signal_fence(memory_order_seq_cst);
        target->passed = 1;
#endif
    }
    atomic_store(&finished, 1);
    return NULL;
}

static int handler_test(int futex_mode) {
    struct sigaction action = { .sa_handler = receive, .sa_flags = SA_ONSTACK };
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGUSR1, &action, NULL)) { perror("sigaction"); return 1; }
    struct target target = { .receives = futex_mode };
    pthread_t thread;
    if (pthread_create(&thread, NULL, wait_for_handler, &target)) return 1;
    int tid;
    while (!(tid = atomic_load(&target.tid))) sched_yield();
    const struct timespec pause = { .tv_nsec = 1000000 };
    for (unsigned i = 0; i < 250 && !atomic_load(&finished); i++) {
        if (send(getpid(), tid, SIGUSR1) && errno != ESRCH) return 2;
        nanosleep(&pause, NULL);
    }
    if (!atomic_load(&finished) || pthread_join(thread, NULL) || !target.passed || caught) return 3;
    puts(futex_mode ? "directed signal interrupted futex OK" : "directed handler rescued busy thread OK");
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    if (!strcmp(argv[1], "pending")) return pending_test();
    if (!strcmp(argv[1], "cpu")) return handler_test(0);
    if (!strcmp(argv[1], "futex")) return handler_test(1);
    return 2;
}

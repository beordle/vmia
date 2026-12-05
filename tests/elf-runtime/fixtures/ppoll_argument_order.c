#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static int expect_error(const char *label, struct timespec *timeout, const uint64_t *mask, size_t mask_size,
                        int expected) {
    errno = 0;
    long result = syscall(SYS_ppoll, NULL, 0, timeout, mask, mask_size);
    if (result == -1 && errno == expected) return 0;
    fprintf(stderr, "%s: returned %ld errno=%d, expected errno=%d\n", label, result, errno, expected);
    return 1;
}

static volatile sig_atomic_t handled;

static void handle(int signal) { handled = signal; }

static int check_mask_restored(void) {
    struct sigaction action = {.sa_handler = handle, .sa_flags = SA_RESTART};
    sigset_t blocked;
    sigemptyset(&action.sa_mask);
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGUSR1);
    if (sigaction(SIGUSR1, &action, NULL) || sigprocmask(SIG_BLOCK, &blocked, NULL) || raise(SIGUSR1)) return 1;

    const uint64_t mask = 0;
    struct timespec timeout = {.tv_sec = 1};
    if (expect_error("unblocked pending signal", &timeout, &mask, sizeof(mask), EINTR)) return 1;
    if (handled != SIGUSR1 || sigprocmask(SIG_SETMASK, NULL, &blocked) || sigismember(&blocked, SIGUSR1) != 1) {
        fputs("ppoll did not deliver SIGUSR1 and restore the original mask\n", stderr);
        return 1;
    }
    return 0;
}

int main(void) {
    struct timespec invalid = {.tv_nsec = 1000000000};
    struct timespec zero = {0};
    const uint64_t mask = 0;
    const uint64_t *bad_mask = (const uint64_t *)(uintptr_t)1;
    struct timespec *bad_timeout = (struct timespec *)(uintptr_t)1;
    int failed = 0;
    failed |= expect_error("invalid timeout before mask read", &invalid, bad_mask, sizeof(mask), EINVAL);
    failed |= expect_error("timeout read before mask size", bad_timeout, &mask, 1, EFAULT);
    failed |= expect_error("valid timeout and bad mask pointer", &zero, bad_mask, sizeof(mask), EFAULT);
    failed |= expect_error("valid timeout and bad mask size", &zero, &mask, 1, EINVAL);
    if (syscall(SYS_ppoll, NULL, 0, &zero, &mask, sizeof(mask)) != 0) return 1;
    failed |= check_mask_restored();
    if (failed) return 1;
    puts("ppoll checks timeout first and restores the signal mask after EINTR");
    return 0;
}

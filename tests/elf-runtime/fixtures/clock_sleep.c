#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

enum { NANOSECONDS = 1000000000, DELAY = 20000000 };
static volatile sig_atomic_t caught;
static atomic_int done;

static void on_signal(int signal) {
    (void)signal;
    caught = 1;
}

static int64_t monotonic_ns(void) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now)) return -1;
    return (int64_t)now.tv_sec * NANOSECONDS + now.tv_nsec;
}

static void *send_signal(void *argument) {
    pthread_t *target = argument;
    const struct timespec delay = {.tv_nsec = DELAY};
    for (int attempt = 0; attempt < 20 && !atomic_load(&done); ++attempt) {
        if (nanosleep(&delay, NULL) || pthread_kill(*target, SIGUSR1)) return argument;
    }
    return NULL;
}

static int check_delay(void) {
    const struct timespec delay = {.tv_nsec = DELAY};
    int64_t start = monotonic_ns();
    if (start < 0 || nanosleep(&delay, NULL) || monotonic_ns() - start < DELAY) return 1;

    start = monotonic_ns();
    if (start < 0 || clock_nanosleep(CLOCK_BOOTTIME, 0, &delay, NULL) || monotonic_ns() - start < DELAY)
        return 2;

    int64_t end = start + 2 * DELAY;
    const struct timespec deadline = {.tv_sec = end / NANOSECONDS, .tv_nsec = end % NANOSECONDS};
    struct timespec remaining = {.tv_sec = 42};
    if (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &deadline, &remaining) || monotonic_ns() < end ||
        remaining.tv_sec != 42 || remaining.tv_nsec != 0)
        return 3;

    const struct timespec invalid = {.tv_nsec = NANOSECONDS};
    if (nanosleep(&invalid, NULL) != -1 || errno != EINVAL) return 4;
    return 0;
}

static int check_interrupt(void) {
    struct sigaction action = {.sa_handler = on_signal, .sa_flags = SA_RESTART};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGUSR1, &action, NULL)) return 5;
    pthread_t target = pthread_self(), sender;
    if (pthread_create(&sender, NULL, send_signal, &target)) return 6;
    const struct timespec request = {.tv_sec = 2};
    struct timespec remaining = {0};
    int result = nanosleep(&request, &remaining);
    int error = errno;
    atomic_store(&done, 1);
    void *send_error = NULL;
    if (pthread_join(sender, &send_error) || send_error || !caught || result != -1 || error != EINTR)
        return 7;
    if (remaining.tv_sec < 0 || remaining.tv_sec >= request.tv_sec || remaining.tv_nsec < 0 ||
        remaining.tv_nsec >= NANOSECONDS || !(remaining.tv_sec || remaining.tv_nsec))
        return 8;
    return 0;
}

int main(void) {
    int error = check_delay();
    if (!error) error = check_interrupt();
    if (error) {
        fprintf(stderr, "clock sleep check %d failed\n", error);
        return 1;
    }
    puts("clock sleeps respect durations, deadlines and signals");
    return 0;
}

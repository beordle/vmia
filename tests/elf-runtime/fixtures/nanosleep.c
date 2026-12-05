#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t received;

static void handle_signal(int sig) { received = sig; }

typedef struct {
    pthread_t sleeper;
    int start;
    int error;
} Sender;

static void *send_signal(void *context) {
    Sender *sender = context;
    char byte;
    if (read(sender->start, &byte, 1) != 1 || poll(NULL, 0, 30) != 0) {
        sender->error = EIO;
    } else {
        sender->error = pthread_kill(sender->sleeper, SIGUSR1);
    }
    return NULL;
}

static int64_t clock_ns(clockid_t clock) {
    struct timespec t;
    if (clock_gettime(clock, &t)) return -1;
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static int check_completion(void) {
    const struct timespec zero = {0, 0}, invalid = {0, 1000000000}, delay = {0, 20000000};
    struct timespec remainder = {7, 17};
    if (syscall(SYS_nanosleep, NULL, NULL) != -1 || errno != EFAULT) return 1;
    if (syscall(SYS_nanosleep, &invalid, NULL) != -1 || errno != EINVAL) return 1;
    if (syscall(SYS_nanosleep, &zero, &remainder)) return 1;
    int64_t start = clock_ns(CLOCK_MONOTONIC);
    if (start < 0 || syscall(SYS_nanosleep, &delay, &remainder)) return 1;
    int64_t elapsed = clock_ns(CLOCK_MONOTONIC) - start;
    if (elapsed < delay.tv_nsec || remainder.tv_sec != 7 || remainder.tv_nsec != 17) return 1;
    return 0;
}

static int check_absolute(void) {
    const clockid_t clocks[] = {CLOCK_MONOTONIC, CLOCK_REALTIME, CLOCK_BOOTTIME};
    for (size_t i = 0; i < sizeof(clocks) / sizeof(clocks[0]); ++i) {
        clockid_t clock = clocks[i];
        int64_t now = clock_ns(clock);
        if (now < 0) return 1;
        const struct timespec past = {0, 0};
        int64_t until = now + 150000000;
        const struct timespec deadline = {until / 1000000000, until % 1000000000};
        struct timespec remainder = {7, 17};
        if (syscall(SYS_clock_nanosleep, clock, TIMER_ABSTIME, &past, &remainder) ||
            syscall(SYS_clock_nanosleep, clock, TIMER_ABSTIME, &deadline, &remainder) ||
            clock_ns(clock) < until || remainder.tv_sec != 7 || remainder.tv_nsec != 17) {
            fprintf(stderr, "absolute clock_nanosleep failed for clock %d\n", clock);
            return 1;
        }
    }
    return 0;
}

static int check_interruption(int absolute) {
    struct sigaction action = {.sa_handler = handle_signal, .sa_flags = SA_RESTART};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGUSR1, &action, NULL)) return 1;
    int start[2];
    if (pipe(start)) return 1;
    Sender sender = {.sleeper = pthread_self(), .start = start[0]};
    pthread_t helper;
    if (pthread_create(&helper, NULL, send_signal, &sender)) return 1;
    if (write(start[1], "x", 1) != 1) return 1;
    struct timespec time = {2, 0}, sentinel = {7, 17};
    if (absolute) {
        if (clock_gettime(CLOCK_MONOTONIC, &time)) return 1;
        time.tv_sec += 2;
    }
    long result = absolute ? syscall(SYS_clock_nanosleep, CLOCK_MONOTONIC, TIMER_ABSTIME, &time, &sentinel)
                           : syscall(SYS_nanosleep, &time, &time);
    int error = errno;
    if (pthread_join(helper, NULL)) return 1;
    close(start[0]);
    close(start[1]);
    int bad_remaining = absolute ? sentinel.tv_sec != 7 || sentinel.tv_nsec != 17
        : time.tv_sec < 0 || time.tv_sec >= 2 || time.tv_nsec < 0 || time.tv_nsec >= 1000000000 ||
          (!time.tv_sec && !time.tv_nsec);
    if (sender.error || received != SIGUSR1 || result != -1 || error != EINTR || bad_remaining) {
        const struct timespec *remaining = absolute ? &sentinel : &time;
        fprintf(stderr, "nanosleep interruption: signal=%d send=%d result=%ld errno=%d remaining=%lld.%09ld\n",
                received, sender.error, result, error, (long long)remaining->tv_sec, remaining->tv_nsec);
        return 1;
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "absolute")) {
        if (check_absolute() || check_interruption(1)) return 1;
        puts("clock_nanosleep reached the absolute deadline and preserved remainder on interruption");
        return 0;
    }
    if (argc != 1) return 2;
    if (check_completion()) {
        fprintf(stderr, "nanosleep failed validation or completed early\n");
        return 1;
    }
    if (check_interruption(0)) return 1;
    puts("nanosleep waited and reported the remainder on interruption");
    return 0;
}

// The clocks, sleeps and random bytes as Linux answers them: time(2), gettimeofday(2),
// clock_gettime(2) and clock_getres(2), nanosleep(2) and clock_nanosleep(2) (their errors, a signal
// that interrupts them, what is left), getrandom(2) (its flags, its limit, a buffer that runs into
// unmapped memory), pipe2(2)'s flags, timerfd, sched_yield. Every line is the same natively and
// under a worker: tests/linux/run.sh and runtime/tools/wine_smoke.sh compare them. Core answers
// all of these on every host (core/syscall.c), each host supplying the primitives alone.

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

static long call(long number, long a, long b, long c, long d) {
    long result = syscall(number, a, b, c, d);
    return result < 0 ? -errno : result;
}

static const char *name(long result) {
    static char text[32];
    switch (result) {
    case -EINVAL: return "EINVAL";
    case -EFAULT: return "EFAULT";
    case -EINTR: return "EINTR";
    case -EOPNOTSUPP: return "EOPNOTSUPP";
    case -ENOSYS: return "ENOSYS";
    default: snprintf(text, sizeof(text), "%ld", result); return text;
    }
}

static int64_t ns_of(struct timespec time) { return (int64_t)time.tv_sec * 1000000000 + time.tv_nsec; }

static int64_t now_ns(clockid_t clock) {
    struct timespec time;
    clock_gettime(clock, &time);
    return ns_of(time);
}

static void on_alarm(int signal) { (void)signal; }

static void times(void) {
    // time(2) as a system call (not the vDSO's): the seconds of the realtime clock, also at *t.
    time_t at = 0;
    long seconds = call(SYS_time, (long)&at, 0, 0, 0);
    struct timeval day;
    gettimeofday(&day, NULL);
    printf("time: agrees with gettimeofday %d, stored %d\n", seconds >= day.tv_sec - 1 && seconds <= day.tv_sec,
           at == seconds);
    printf("time NULL: positive %d\n", call(SYS_time, 0, 0, 0, 0) > 0);
    printf("time bad pointer: %s\n", name(call(SYS_time, 8, 0, 0, 0)));
    // gettimeofday's zone: written, zero.
    struct timezone zone = {123, 456};
    long status = call(SYS_gettimeofday, (long)&day, (long)&zone, 0, 0);
    printf("gettimeofday: %s, zone %d %d, usec in range %d\n", name(status), zone.tz_minuteswest, zone.tz_dsttime,
           day.tv_usec >= 0 && day.tv_usec < 1000000);
    printf("gettimeofday NULL: %s\n", name(call(SYS_gettimeofday, 0, 0, 0, 0)));
    printf("gettimeofday bad pointer: %s\n", name(call(SYS_gettimeofday, 8, 0, 0, 0)));
    // clock_gettime: each clock Linux has, and one it has not.
    static const struct {
        clockid_t id;
        const char *name;
    } clocks[] = {{CLOCK_REALTIME, "REALTIME"}, {CLOCK_MONOTONIC, "MONOTONIC"},
                  {CLOCK_MONOTONIC_RAW, "MONOTONIC_RAW"}, {CLOCK_REALTIME_COARSE, "REALTIME_COARSE"},
                  {CLOCK_MONOTONIC_COARSE, "MONOTONIC_COARSE"}, {CLOCK_BOOTTIME, "BOOTTIME"},
                  {CLOCK_PROCESS_CPUTIME_ID, "PROCESS_CPUTIME_ID"}, {CLOCK_THREAD_CPUTIME_ID, "THREAD_CPUTIME_ID"}};
    for (size_t index = 0; index < sizeof(clocks) / sizeof(clocks[0]); ++index) {
        struct timespec value = {-1, -1}, resolution = {-1, -1};
        long got = call(SYS_clock_gettime, clocks[index].id, (long)&value, 0, 0);
        long res = call(SYS_clock_getres, clocks[index].id, (long)&resolution, 0, 0);
        printf("clock %s: %s, valid %d; getres %s, at most 10 ms %d\n", clocks[index].name, name(got),
               value.tv_sec >= 0 && value.tv_nsec >= 0 && value.tv_nsec < 1000000000, name(res),
               resolution.tv_sec == 0 && resolution.tv_nsec > 0 && resolution.tv_nsec <= 10000000);
    }
    struct timespec value;
    printf("clock 42: %s\n", name(call(SYS_clock_gettime, 42, (long)&value, 0, 0)));
    printf("clock_gettime NULL: %s\n", name(call(SYS_clock_gettime, CLOCK_MONOTONIC, 0, 0, 0)));
    printf("clock_getres NULL: %s\n", name(call(SYS_clock_getres, CLOCK_MONOTONIC, 0, 0, 0)));
    // The coarse clocks are never ahead of the precise ones read after them.
    struct timespec coarse, precise;
    clock_gettime(CLOCK_MONOTONIC_COARSE, &coarse);
    clock_gettime(CLOCK_MONOTONIC, &precise);
    printf("coarse not ahead %d\n", ns_of(coarse) <= ns_of(precise));
}

static void sleeps(void) {
    struct timespec short_one = {0, 20000000}, left = {7, 7};
    int64_t start = now_ns(CLOCK_MONOTONIC);
    long status = call(SYS_nanosleep, (long)&short_one, (long)&left, 0, 0);
    int64_t slept = now_ns(CLOCK_MONOTONIC) - start;
    printf("nanosleep 20 ms: %s, slept enough %d, left untouched %d\n", name(status), slept >= 20000000,
           left.tv_sec == 7 && left.tv_nsec == 7);
    struct timespec zero = {0, 0};
    printf("nanosleep 0: %s\n", name(call(SYS_nanosleep, (long)&zero, 0, 0, 0)));
    struct timespec bad = {0, 1000000000};
    printf("nanosleep nsec 1e9: %s\n", name(call(SYS_nanosleep, (long)&bad, 0, 0, 0)));
    bad = (struct timespec){-1, 0};
    printf("nanosleep negative: %s\n", name(call(SYS_nanosleep, (long)&bad, 0, 0, 0)));
    printf("nanosleep bad pointer: %s\n", name(call(SYS_nanosleep, 8, 0, 0, 0)));
    // A handler interrupts it: EINTR, and what is left at *rem.
    struct sigaction action = {.sa_handler = on_alarm};
    sigaction(SIGALRM, &action, NULL);
    struct itimerval soon = {.it_value = {0, 50000}};
    setitimer(ITIMER_REAL, &soon, NULL);
    struct timespec long_one = {5, 0};
    left = (struct timespec){0, 0};
    start = now_ns(CLOCK_MONOTONIC);
    status = call(SYS_nanosleep, (long)&long_one, (long)&left, 0, 0);
    slept = now_ns(CLOCK_MONOTONIC) - start;
    printf("nanosleep interrupted: %s, early %d, left in range %d\n", name(status), slept < 2000000000,
           left.tv_sec >= 3 && left.tv_sec <= 4 && left.tv_nsec >= 0 && left.tv_nsec < 1000000000);
    // The same with SA_RESTART: a sleep is never restarted after a handler.
    action.sa_flags = SA_RESTART;
    sigaction(SIGALRM, &action, NULL);
    setitimer(ITIMER_REAL, &soon, NULL);
    printf("nanosleep interrupted, SA_RESTART: %s\n", name(call(SYS_nanosleep, (long)&long_one, 0, 0, 0)));
    // clock_nanosleep: its clocks, relative and absolute, a time already past, flags it ignores.
    printf("clock_nanosleep REALTIME 20 ms: %s\n",
           name(call(SYS_clock_nanosleep, CLOCK_REALTIME, 0, (long)&short_one, 0)));
    printf("clock_nanosleep BOOTTIME 20 ms: %s\n",
           name(call(SYS_clock_nanosleep, CLOCK_BOOTTIME, 0, (long)&short_one, 0)));
    struct timespec until;
    clock_gettime(CLOCK_MONOTONIC, &until);
    int64_t target = ns_of(until) + 20000000;
    until = (struct timespec){target / 1000000000, target % 1000000000};
    status = call(SYS_clock_nanosleep, CLOCK_MONOTONIC, TIMER_ABSTIME, (long)&until, 0);
    printf("clock_nanosleep MONOTONIC absolute: %s, reached %d\n", name(status), now_ns(CLOCK_MONOTONIC) >= target);
    clock_gettime(CLOCK_REALTIME, &until);
    target = ns_of(until) + 20000000;
    until = (struct timespec){target / 1000000000, target % 1000000000};
    status = call(SYS_clock_nanosleep, CLOCK_REALTIME, TIMER_ABSTIME, (long)&until, 0);
    printf("clock_nanosleep REALTIME absolute: %s, reached %d\n", name(status), now_ns(CLOCK_REALTIME) >= target);
    struct timespec past = {1, 0};
    printf("clock_nanosleep past: %s\n", name(call(SYS_clock_nanosleep, CLOCK_MONOTONIC, TIMER_ABSTIME, (long)&past, 0)));
    printf("clock_nanosleep other flags: %s\n", name(call(SYS_clock_nanosleep, CLOCK_MONOTONIC, 6, (long)&zero, 0)));
    printf("clock_nanosleep THREAD_CPUTIME_ID: %s\n",
           name(call(SYS_clock_nanosleep, CLOCK_THREAD_CPUTIME_ID, 0, (long)&short_one, 0)));
    printf("clock_nanosleep MONOTONIC_RAW: %s\n",
           name(call(SYS_clock_nanosleep, CLOCK_MONOTONIC_RAW, 0, (long)&short_one, 0)));
    printf("clock_nanosleep MONOTONIC_COARSE: %s\n",
           name(call(SYS_clock_nanosleep, CLOCK_MONOTONIC_COARSE, 0, (long)&short_one, 0)));
    printf("clock_nanosleep 42: %s\n", name(call(SYS_clock_nanosleep, 42, 0, (long)&short_one, 0)));
    printf("clock_nanosleep bad pointer: %s\n", name(call(SYS_clock_nanosleep, CLOCK_MONOTONIC, 0, 8, 0)));
    // An absolute sleep that a handler interrupts: EINTR, and nothing at *rem.
    action.sa_flags = 0;
    sigaction(SIGALRM, &action, NULL);
    setitimer(ITIMER_REAL, &soon, NULL);
    clock_gettime(CLOCK_MONOTONIC, &until);
    until.tv_sec += 5;
    left = (struct timespec){7, 7};
    status = call(SYS_clock_nanosleep, CLOCK_MONOTONIC, TIMER_ABSTIME, (long)&until, (long)&left);
    printf("clock_nanosleep absolute interrupted: %s, left untouched %d\n", name(status),
           left.tv_sec == 7 && left.tv_nsec == 7);
    // A signal the process ignores does not end it.
    signal(SIGALRM, SIG_IGN);
    setitimer(ITIMER_REAL, &soon, NULL);
    struct timespec fifty = {0, 50000000};
    start = now_ns(CLOCK_MONOTONIC);
    status = call(SYS_nanosleep, (long)&fifty, 0, 0, 0);
    printf("nanosleep with an ignored signal: %s, slept enough %d\n", name(status),
           now_ns(CLOCK_MONOTONIC) - start >= 50000000);
    // The timer may not have fired yet on a busy machine: disarmed before the default comes back.
    setitimer(ITIMER_REAL, &(struct itimerval){0}, NULL);
    signal(SIGALRM, SIG_DFL);
}

static void randoms(void) {
    unsigned char buffer[64], zero[64] = {0};
    memset(buffer, 0, sizeof(buffer));
    long got = call(SYS_getrandom, (long)buffer, sizeof(buffer), 0, 0);
    printf("getrandom 64: %s, filled %d\n", name(got), memcmp(buffer, zero, sizeof(buffer)) != 0);
    static const long flags[] = {1, 2, 3, 4, 5, 6, 7, 8, 0x10};
    for (size_t index = 0; index < sizeof(flags) / sizeof(flags[0]); ++index)
        printf("getrandom flags %#lx: %s\n", flags[index], name(call(SYS_getrandom, (long)buffer, 16, flags[index], 0)));
    printf("getrandom 0 bytes: %s\n", name(call(SYS_getrandom, (long)buffer, 0, 0, 0)));
    printf("getrandom 0 bytes, bad pointer: %s\n", name(call(SYS_getrandom, 8, 0, 0, 0)));
    printf("getrandom bad pointer: %s\n", name(call(SYS_getrandom, 8, 16, 0, 0)));
    // A buffer that runs into an unmapped page: what fits before it.
    long page = sysconf(_SC_PAGESIZE);
    unsigned char *pages = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    munmap(pages + page, page);
    printf("getrandom into unmapped memory: %s\n", name(call(SYS_getrandom, (long)(pages + page - 100), 300, 0, 0)));
    munmap(pages, page);
    // A large request: Linux gives at most 32 MiB - 1 at once.
    size_t large = 48u << 20;
    unsigned char *big = mmap(NULL, large, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    printf("getrandom 48 MiB: %s\n", name(call(SYS_getrandom, (long)big, (long)large, 0, 0)));
    munmap(big, large);
}

static void others(void) {
    int ends[2] = {-1, -1};
    printf("pipe2 bad flags: %s\n", name(call(SYS_pipe2, (long)ends, O_APPEND, 0, 0)));
    printf("pipe2 bad pointer: %s\n", name(call(SYS_pipe2, 8, 0, 0, 0)));
    long status = call(SYS_pipe2, (long)ends, O_CLOEXEC | O_NONBLOCK, 0, 0);
    printf("pipe2 O_CLOEXEC|O_NONBLOCK: %s, cloexec %d, nonblock %d\n", name(status),
           (fcntl(ends[0], F_GETFD) & FD_CLOEXEC) != 0, (fcntl(ends[1], F_GETFL) & O_NONBLOCK) != 0);
    char byte = 'x';
    printf("pipe2 carries a byte %d\n", write(ends[1], &byte, 1) == 1 && read(ends[0], &byte, 1) == 1 && byte == 'x');
    close(ends[0]);
    close(ends[1]);
    int timer = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
    struct itimerspec soon = {.it_value = {0, 20000000}};
    printf("timerfd_settime: %d\n", timerfd_settime(timer, 0, &soon, NULL));
    uint64_t expirations = 0;
    printf("timerfd expired %d\n", read(timer, &expirations, sizeof(expirations)) == 8 && expirations == 1);
    close(timer);
    printf("timerfd_create bad clock: %s\n", name(call(SYS_timerfd_create, 42, 0, 0, 0)));
    printf("sched_yield: %s\n", name(call(SYS_sched_yield, 0, 0, 0, 0)));
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    times();
    sleeps();
    randoms();
    others();
    return 0;
}

// The system clock as a kernel keeps it: settimeofday and clock_settime set the wall clock that
// every reader then sees (clock_gettime through the vDSO and the system call, gettimeofday, time,
// another process), and absolute timerfds with TFD_TIMER_CANCEL_ON_SET hear of it; the time zone
// settimeofday sets is what gettimeofday gives back; only CAP_SYS_TIME may set either. With an
// RTC (/dev/rtc0) the alarm clocks read their base clocks and take timers and sleeps from those with
// CAP_WAKE_ALARM; the RTC's time is read and set through its ioctls and shown in sysfs. Without one
// they are what Linux makes them then (EINVAL to read, EOPNOTSUPP to sleep on or arm a timer).
//
// Run as root (natively: it moves this machine's clock forward an hour and back). Prints PASSED.

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(cond)                                                                                         \
    do {                                                                                                    \
        if (!(cond)) {                                                                                      \
            fprintf(stderr, "line %d: %s (errno %d)\n", __LINE__, #cond, errno);                            \
            exit(1);                                                                                        \
        }                                                                                                   \
    } while (0)

enum { CLOCK_REALTIME_ALARM_ = 8, CLOCK_BOOTTIME_ALARM_ = 9, HOUR = 3600 };

struct linux_timezone {
    int minuteswest, dsttime;
};

struct rtc_time_ {
    int tm_sec, tm_min, tm_hour, tm_mday, tm_mon, tm_year, tm_wday, tm_yday, tm_isdst;
};
#define RTC_RD_TIME_ _IOR('p', 0x09, struct rtc_time_)
#define RTC_SET_TIME_ _IOW('p', 0x0a, struct rtc_time_)

static int64_t ns_of(struct timespec t) { return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec; }

static int64_t raw_now(int clock) {
    struct timespec t;
    CHECK(syscall(SYS_clock_gettime, clock, &t) == 0);
    return ns_of(t);
}

static int64_t vdso_now(int clock) {
    struct timespec t;
    CHECK(clock_gettime(clock, &t) == 0);
    return ns_of(t);
}

static void set_realtime(int64_t ns) {
    struct timespec t = {ns / 1000000000, ns % 1000000000};
    CHECK(clock_settime(CLOCK_REALTIME, &t) == 0);
}

// The calling process without the capabilities a root user has: a child that runs as nobody.
static void as_nobody(void) { CHECK(setgid(65534) == 0 && setuid(65534) == 0); }

static void check_time_zone(void) {
    struct linux_timezone zone = {0, 1}, seen = {-1, -1}, utc = {0, 0};
    CHECK(syscall(SYS_settimeofday, NULL, &zone) == 0);
    CHECK(syscall(SYS_gettimeofday, NULL, &seen) == 0);
    CHECK(seen.minuteswest == 0 && seen.dsttime == 1);
    struct linux_timezone wide = {16 * 60, 0};
    errno = 0;
    CHECK(syscall(SYS_settimeofday, NULL, &wide) == -1 && errno == EINVAL);
    CHECK(syscall(SYS_settimeofday, NULL, &utc) == 0);
    CHECK(syscall(SYS_gettimeofday, NULL, &seen) == 0 && seen.dsttime == 0);
    struct timeval bad = {1, 1000000};
    errno = 0;
    CHECK(syscall(SYS_settimeofday, &bad, NULL) == -1 && errno == EINVAL);
}

static void check_settime(void) {
    struct timespec t = {0, 0};
    errno = 0;
    CHECK(clock_settime(CLOCK_MONOTONIC, &t) == -1 && errno == EINVAL);
    t = (struct timespec){1, 1000000000};
    errno = 0;
    CHECK(clock_settime(CLOCK_REALTIME, &t) == -1 && errno == EINVAL);

    // An absolute timerfd that asks to hear of a change of the clock.
    int cancel = timerfd_create(CLOCK_REALTIME, TFD_NONBLOCK);
    CHECK(cancel >= 0);
    struct itimerspec far = {.it_value = {time(NULL) + 100 * HOUR, 0}};
    CHECK(timerfd_settime(cancel, TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET, &far, NULL) == 0);

    int64_t before = raw_now(CLOCK_REALTIME), mono = raw_now(CLOCK_MONOTONIC);
    set_realtime(before + (int64_t)HOUR * 1000000000);
    int64_t moved = raw_now(CLOCK_REALTIME) - before;
    CHECK(moved >= (int64_t)HOUR * 1000000000 && moved < (int64_t)(HOUR + 5) * 1000000000);
    moved = vdso_now(CLOCK_REALTIME) - before;
    CHECK(moved >= (int64_t)HOUR * 1000000000 && moved < (int64_t)(HOUR + 5) * 1000000000);
    CHECK(time(NULL) >= before / 1000000000 + HOUR);
    struct timeval tv;
    CHECK(gettimeofday(&tv, NULL) == 0 && tv.tv_sec >= before / 1000000000 + HOUR);
    // The monotonic clock does not move with it.
    CHECK(raw_now(CLOCK_MONOTONIC) - mono < (int64_t)5 * 1000000000);
    uint64_t expirations;
    errno = 0;
    CHECK(read(cancel, &expirations, sizeof(expirations)) == -1 && errno == ECANCELED);
    close(cancel);

    // Another process sees the clock as it is now.
    int pipes[2];
    CHECK(pipe(pipes) == 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        int64_t seen = vdso_now(CLOCK_REALTIME);
        _exit(write(pipes[1], &seen, sizeof(seen)) == sizeof(seen) ? 0 : 1);
    }
    int64_t seen = 0;
    CHECK(read(pipes[0], &seen, sizeof(seen)) == sizeof(seen));
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(seen - before >= (int64_t)HOUR * 1000000000);
    close(pipes[0]);
    close(pipes[1]);

    // Back to where it was, less what passed meanwhile.
    set_realtime(raw_now(CLOCK_REALTIME) - (int64_t)HOUR * 1000000000);
    moved = raw_now(CLOCK_REALTIME) - before;
    CHECK(moved >= 0 && moved < (int64_t)5 * 1000000000);

    // Without CAP_SYS_TIME neither may be set.
    child = fork();
    CHECK(child >= 0);
    if (!child) {
        as_nobody();
        struct timespec now;
        clock_gettime(CLOCK_REALTIME, &now);
        errno = 0;
        if (clock_settime(CLOCK_REALTIME, &now) != -1 || errno != EPERM) _exit(2);
        struct linux_timezone zone = {0, 0};
        errno = 0;
        if (syscall(SYS_settimeofday, NULL, &zone) != -1 || errno != EPERM) _exit(3);
        _exit(0);
    }
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static int days_since_epoch(int year, int month, int day) { // month 1-12
    year -= month <= 2;
    int era = (year >= 0 ? year : year - 399) / 400;
    int yoe = year - era * 400;
    int doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static int64_t rtc_seconds(const struct rtc_time_ *tm) {
    return (int64_t)days_since_epoch(tm->tm_year + 1900, tm->tm_mon + 1, tm->tm_mday) * 86400 + tm->tm_hour * 3600 +
           tm->tm_min * 60 + tm->tm_sec;
}

static void read_text(const char *path, char *out, size_t size) {
    int fd = open(path, O_RDONLY);
    CHECK(fd >= 0);
    ssize_t got = read(fd, out, size - 1);
    CHECK(got > 0);
    out[got] = 0;
    close(fd);
}

static void check_rtc(void) {
    int fd = open("/dev/rtc0", O_RDONLY);
    CHECK(fd >= 0);
    struct rtc_time_ tm;
    CHECK(ioctl(fd, RTC_RD_TIME_, &tm) == 0);
    int64_t rtc = rtc_seconds(&tm), now = time(NULL);
    CHECK(rtc - now < 3 && now - rtc < 3); // the RTC keeps UTC
    CHECK(tm.tm_wday == (int)((days_since_epoch(tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday) + 4) % 7));

    char text[64];
    read_text("/sys/class/rtc/rtc0/hctosys", text, sizeof(text));
    CHECK(!strcmp(text, "1\n"));
    read_text("/sys/class/rtc/rtc0/since_epoch", text, sizeof(text));
    int64_t since = strtoll(text, NULL, 10);
    CHECK(since - now < 3 && now - since < 3);

    // Set an hour ahead, read back, and set it back.
    struct rtc_time_ ahead = tm;
    ahead.tm_hour = (tm.tm_hour + 1) % 24;
    if (ahead.tm_hour == 0) ahead.tm_hour = tm.tm_hour - 1; // stay within the day
    CHECK(ioctl(fd, RTC_SET_TIME_, &ahead) == 0);
    struct rtc_time_ again;
    CHECK(ioctl(fd, RTC_RD_TIME_, &again) == 0);
    int64_t delta = rtc_seconds(&again) - rtc_seconds(&ahead);
    CHECK(delta >= 0 && delta < 3);
    struct rtc_time_ bad = tm;
    bad.tm_mon = 12;
    errno = 0;
    CHECK(ioctl(fd, RTC_SET_TIME_, &bad) == -1 && errno == EINVAL);
    // Back by as much as it was moved.
    CHECK(ioctl(fd, RTC_RD_TIME_, &again) == 0);
    time_t back_seconds = (time_t)(rtc_seconds(&again) - (rtc_seconds(&ahead) - rtc_seconds(&tm)));
    struct tm utc;
    gmtime_r(&back_seconds, &utc);
    struct rtc_time_ restored = {utc.tm_sec, utc.tm_min, utc.tm_hour, utc.tm_mday, utc.tm_mon, utc.tm_year, 0, 0, 0};
    CHECK(ioctl(fd, RTC_SET_TIME_, &restored) == 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        as_nobody();
        struct rtc_time_ read_only;
        if (ioctl(fd, RTC_RD_TIME_, &read_only)) _exit(2);
        errno = 0;
        if (ioctl(fd, RTC_SET_TIME_, &read_only) != -1 || errno != EACCES) _exit(3);
        _exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    close(fd);
}

static void check_alarm_clocks(int rtc) {
    for (int clock = CLOCK_REALTIME_ALARM_; clock <= CLOCK_BOOTTIME_ALARM_; ++clock) {
        int base = clock == CLOCK_REALTIME_ALARM_ ? CLOCK_REALTIME : CLOCK_BOOTTIME;
        struct timespec t;
        timer_t timer;
        struct sigevent event = {.sigev_notify = SIGEV_NONE};
        struct timespec nap = {0, 1000000};
        int fd = timerfd_create(clock, 0);
        CHECK(fd >= 0);
        close(fd);
        if (!rtc) {
            errno = 0;
            CHECK(clock_gettime(clock, &t) == -1 && errno == EINVAL);
            CHECK(syscall(SYS_timer_create, clock, &event, &timer) == -1 && errno == EOPNOTSUPP);
            CHECK(clock_nanosleep(clock, 0, &nap, NULL) == EOPNOTSUPP);
            continue;
        }
        int64_t before = raw_now(base);
        int64_t alarm = raw_now(clock);
        CHECK(alarm >= before && alarm - before < (int64_t)1000000000);
        CHECK(clock_getres(clock, &t) == 0 && t.tv_sec == 0 && t.tv_nsec > 0);
        CHECK(syscall(SYS_timer_create, clock, &event, &timer) == 0);
        CHECK(syscall(SYS_timer_delete, timer) == 0);
        CHECK(clock_nanosleep(clock, 0, &nap, NULL) == 0);
        CHECK(clock_nanosleep(clock, 2, &nap, NULL) == EINVAL); // flags other than TIMER_ABSTIME
        pid_t child = fork();
        CHECK(child >= 0);
        if (!child) {
            as_nobody();
            errno = 0;
            if (syscall(SYS_timer_create, clock, &event, &timer) != -1 || errno != EPERM) _exit(2);
            if (clock_nanosleep(clock, 0, &nap, NULL) != EPERM) _exit(3);
            errno = 0;
            if (timerfd_create(clock, 0) != -1 || errno != EPERM) _exit(4);
            _exit(0);
        }
        int status;
        CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
}

int main(void) {
    if (geteuid() != 0) {
        printf("SKIPPED: not root\n");
        return 0;
    }
    check_time_zone();
    check_settime();
    int rtc = access("/dev/rtc0", F_OK) == 0;
    if (rtc) check_rtc();
    check_alarm_clocks(rtc);
    printf("rtc %s\nPASSED\n", rtc ? "yes" : "no");
    return 0;
}

// The instance's real-time clock (core/fs/rtc.h).

#include "core/fs/rtc.h"
#include "core/guest.h"
#include "core/linux_errno.h"
#include "core/task/clock.h"
#include "core/task/cred.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// struct rtc_time: the fields of struct tm Linux's RTCs keep, each an int.
typedef struct {
    int32_t sec, min, hour, mday, mon, year, wday, yday, isdst;
} RtcTime;

enum {
    RTC_RD_TIME = 0x80247009u,  // _IOR('p', 0x09, struct rtc_time)
    RTC_SET_TIME = 0x4024700au, // _IOW('p', 0x0a, struct rtc_time)
    SECONDS_PER_DAY = 86400,
};

static int leap(int64_t year) { return (year % 4 == 0 && year % 100 != 0) || year % 400 == 0; }

static int month_days(int month, int64_t year) { // month 0-11
    static const int days[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    return days[month] + (month == 1 && leap(year));
}

// Days since 1970-01-01 of a civil date (month 1-12), and back (Howard Hinnant's algorithms).
static int64_t days_from_civil(int64_t year, int month, int day) {
    year -= month <= 2;
    int64_t era = (year >= 0 ? year : year - 399) / 400;
    int64_t yoe = year - era * 400;
    int64_t doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static void civil_from_days(int64_t days, int64_t *year, int *month, int *day) {
    days += 719468;
    int64_t era = (days >= 0 ? days : days - 146096) / 146097;
    int64_t doe = days - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    int64_t mp = (5 * doy + 2) / 153;
    *day = (int)(doy - (153 * mp + 2) / 5 + 1);
    *month = (int)(mp < 10 ? mp + 3 : mp - 9);
    *year = yoe + era * 400 + (*month <= 2);
}

// Linux's rtc_time64_to_tm.
static RtcTime time_of(int64_t seconds) {
    int64_t days = seconds / SECONDS_PER_DAY, rest = seconds % SECONDS_PER_DAY;
    if (rest < 0) rest += SECONDS_PER_DAY, days -= 1;
    int64_t year;
    int month, day;
    civil_from_days(days, &year, &month, &day);
    RtcTime tm = {.sec = (int32_t)(rest % 60), .min = (int32_t)(rest / 60 % 60), .hour = (int32_t)(rest / 3600),
                  .mday = day, .mon = month - 1, .year = (int32_t)(year - 1900),
                  .wday = (int32_t)(((days % 7) + 11) % 7), // 1970-01-01 was a Thursday
                  .yday = (int32_t)(days - days_from_civil(year, 1, 1))};
    return tm;
}

// Linux's rtc_valid_tm.
static int valid(const RtcTime *tm) {
    return tm->year >= 70 && tm->year <= INT32_MAX - 1900 && (uint32_t)tm->mon < 12 && tm->mday >= 1 &&
           tm->mday <= month_days(tm->mon, (int64_t)tm->year + 1900) && (uint32_t)tm->hour < 24 &&
           (uint32_t)tm->min < 60 && (uint32_t)tm->sec < 60;
}

static int64_t seconds_of(const RtcTime *tm) {
    return days_from_civil((int64_t)tm->year + 1900, tm->mon + 1, tm->mday) * SECONDS_PER_DAY + tm->hour * 3600 +
           tm->min * 60 + tm->sec;
}

static int64_t rtc_seconds(void) {
    int64_t ns = kernel_clock_rtc_ns();
    return ns >= 0 ? ns / 1000000000 : -((-ns + 999999999) / 1000000000);
}

int64_t kernel_rtc_ioctl(const KernelCredentials *cred, const GuestMemory *memory, uint32_t request,
                         uint64_t argument) {
    RtcTime tm;
    switch (request) {
    case RTC_RD_TIME:
        tm = time_of(rtc_seconds());
        return guest_copy_out(memory, argument, &tm, sizeof(tm)) ? -LINUX_EFAULT : 0;
    case RTC_SET_TIME:
        if (!kernel_cred_capable(cred, KERNEL_CAP_SYS_TIME)) return -LINUX_EACCES;
        if (guest_copy_in(memory, argument, &tm, sizeof(tm))) return -LINUX_EFAULT;
        if (!valid(&tm)) return -LINUX_EINVAL;
        kernel_clock_set_rtc_ns(seconds_of(&tm) * 1000000000);
        return 0;
    default: return -LINUX_ENOTTY;
    }
}

const char *const kernel_rtc_attributes[] = {"date", "dev", "hctosys", "max_user_freq", "name",
                                             "since_epoch", "time", "uevent", NULL};

char *kernel_rtc_attribute(const char *name, size_t *length) {
    char text[96];
    int64_t seconds = rtc_seconds();
    RtcTime tm = time_of(seconds);
    if (!strcmp(name, "date"))
        snprintf(text, sizeof(text), "%04lld-%02d-%02d\n", (long long)tm.year + 1900, tm.mon + 1, tm.mday);
    else if (!strcmp(name, "time")) snprintf(text, sizeof(text), "%02d:%02d:%02d\n", tm.hour, tm.min, tm.sec);
    else if (!strcmp(name, "since_epoch")) snprintf(text, sizeof(text), "%lld\n", (long long)seconds);
    else if (!strcmp(name, "hctosys")) snprintf(text, sizeof(text), "1\n"); // the system's time came from it
    else if (!strcmp(name, "name")) snprintf(text, sizeof(text), "vmia_rtc vmia_rtc\n");
    else if (!strcmp(name, "dev")) snprintf(text, sizeof(text), "%d:%d\n", KERNEL_RTC_MAJOR, KERNEL_RTC_MINOR);
    else if (!strcmp(name, "max_user_freq")) snprintf(text, sizeof(text), "64\n");
    else if (!strcmp(name, "uevent"))
        snprintf(text, sizeof(text), "MAJOR=%d\nMINOR=%d\nDEVNAME=rtc0\n", KERNEL_RTC_MAJOR, KERNEL_RTC_MINOR);
    else return NULL;
    *length = strlen(text);
    char *copy = malloc(*length + 1);
    if (copy) memcpy(copy, text, *length + 1);
    return copy;
}

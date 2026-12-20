#ifndef VMIA_CORE_FS_RTC_H
#define VMIA_CORE_FS_RTC_H

// The instance's real-time clock, as Linux's rtc-dev shows a machine's: /dev/rtc0 (devfs, 254:0)
// and /sys/class/rtc/rtc0 (sysfs; refactor/43-android-devices.md, "RTC 与系统时钟"). Its time is
// the instance's RTC (core/task/clock.h, KernelClockWall.rtc_offset), UTC apart from the system
// clock, as a hardware clock is. It is what Linux's alarm clocks need to be there
// (CLOCK_REALTIME_ALARM, CLOCK_BOOTTIME_ALARM) and what the time is taken from at boot (hctosys).
//
// Not done: the RTC's interrupts (RTC_AIE_ON, RTC_UIE_ON, RTC_PIE_ON, RTC_WKALM_SET and the read
// that waits for one: ENOTTY and EINVAL), its epoch and parameters, and wakealarm.

#include "core/task/cred.h"

#include <stddef.h>
#include <stdint.h>

struct GuestMemory;

enum { KERNEL_RTC_MAJOR = 254, KERNEL_RTC_MINOR = 0 };

// An ioctl on /dev/rtc0 by a caller with `cred`: RTC_RD_TIME, and RTC_SET_TIME (CAP_SYS_TIME, as
// Linux's EACCES without it; a time rtc_valid_tm refuses is EINVAL). ENOTTY for any other.
int64_t kernel_rtc_ioctl(const KernelCredentials *cred, const struct GuestMemory *memory, uint32_t request,
                         uint64_t argument);
// A file of the RTC's sysfs directory, by its name ("date", "time", "since_epoch", "hctosys",
// "name", "dev", "max_user_freq", "uevent"): its contents (the caller frees them), or NULL for no
// such file or no memory. kernel_rtc_attributes lists them, ending in NULL.
char *kernel_rtc_attribute(const char *name, size_t *length);
extern const char *const kernel_rtc_attributes[];

#endif

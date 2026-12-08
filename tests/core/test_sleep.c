// nanosleep (core/task/clock.h): what a sleep that a signal ends leaves in its remainder. A wait the
// signal ends after the time is up has slept enough: the call returns 0 and writes nothing, as
// Linux's; before it, EINTR and the time still to go, never more than was asked.

#include "check.h"
#include "errno_map.h"
#include "core/host.h"
#include "core/host_sync.h"
#include "core/task/clock.h"
#include "core/task/sys_signal.h"

#include <string.h>
#include <time.h>

enum { SIGUSR1_ = 10, REQUEST_NS = 2000000, LATE_NS = 1000000 };

static unsigned char guest[64];
static GuestRegion region;
static GuestMemory memory;
static KernelProcess process;
static int late; // whether the host's sleep ends after the deadline or at once

static uint64_t at(size_t offset) { return (uint64_t)(uintptr_t)(guest + offset); }

static void host_sleep(int64_t ns) {
    struct timespec delay = {ns / 1000000000, ns % 1000000000};
    while (nanosleep(&delay, &delay)) {}
}

// The host's sleep: a signal arrives for the thread, once the deadline has passed (late) or at once.
static int sleep_until(KernelTask *task, int64_t deadline_ns) {
    if (late) {
        int64_t left = deadline_ns - kernel_clock_monotonic_ns();
        host_sleep((left > 0 ? left : 0) + LATE_NS);
    }
    LinuxSignalfdSiginfo info = {.ssi_signo = SIGUSR1_, .ssi_code = LINUX_SI_TKILL};
    kernel_signal_post(task->process, task, HOST_SIGNAL_THREAD, &info);
    return -LINUX_EINTR;
}

static void posted(KernelProcess *p) { (void)p; }

static const HostThread thread = {.signal_posted = posted, .sleep_until = sleep_until};
static const Host host = {.thread = &thread};

// nanosleep(2 ms) whose sleep a signal ends; the remainder starts as `sentinel`.
static int64_t interrupted(int ends_late, KernelTimespec *remainder) {
    static const KernelTimespec sentinel = {.sec = 77, .nsec = 77};
    KernelTimespec request = {.sec = 0, .nsec = REQUEST_NS};
    memcpy(guest, &request, sizeof(request));
    memcpy(guest + 32, &sentinel, sizeof(sentinel));
    KernelTask task = {.process = &process};
    late = ends_late;
    int64_t result = kernel_nanosleep_guest(&task, at(0), at(32));
    memcpy(remainder, guest + 32, sizeof(*remainder));
    return result;
}

int main(void) {
    region = (GuestRegion){.start = {(uint64_t)(uintptr_t)guest}, .size = sizeof(guest), .permissions = GUEST_READ | GUEST_WRITE};
    memory = (GuestMemory){.regions = &region, .region_count = 1, .page_size = 4096};
    process = (KernelProcess){.machine = GUEST_X86_64, .memory = &memory, .host = &host};
    kernel_locks_init(&process.locks);
    process.actions[SIGUSR1_ - 1] = (LinuxSigAction){.handler = 0x401000};

    KernelTimespec remainder;
    // The signal comes after the deadline: the sleep is over.
    CHECK_EQ(interrupted(1, &remainder), 0);
    CHECK_EQ(remainder.sec, 77);
    CHECK_EQ(remainder.nsec, 77);
    // Before it: EINTR, with at most what was asked still to go.
    CHECK_EQ(interrupted(0, &remainder), -LINUX_EINTR);
    CHECK_EQ(remainder.sec, 0);
    CHECK(remainder.nsec > 0 && remainder.nsec <= REQUEST_NS);
    return check_result();
}

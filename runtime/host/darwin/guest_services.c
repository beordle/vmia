#include "guest_services.h"

#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdlib.h>
#include <time.h>

#include "host/posix/errno_map.h"

int64_t darwin_guest_random(const GuestMemory *memory, const uint64_t args[6]) {
    if ((args[2] & ~UINT64_C(7)) || (args[2] & 6) == 6) return -LINUX_EINVAL;
    if (!args[1]) return 0;
    size_t limit = INT32_MAX & ~(memory->page_size - 1);
    size_t request = args[1] < limit ? (size_t)args[1] : limit;
    size_t size = guest_memory_piece_prefix(memory, (GuestAddress){args[0]}, request, GUEST_WRITE);
    if (!size) return -LINUX_EFAULT;
    arc4random_buf(guest_memory_data(memory, args[0]), size);
    return (int64_t)size;
}

int darwin_sample_clock(uint32_t id, int resolution, int64_t output[2]) {
    static const clockid_t clocks[] = {
        CLOCK_REALTIME, CLOCK_UPTIME_RAW, CLOCK_PROCESS_CPUTIME_ID, CLOCK_THREAD_CPUTIME_ID,
        CLOCK_UPTIME_RAW, CLOCK_REALTIME, CLOCK_UPTIME_RAW, CLOCK_MONOTONIC,
    };
    if (id >= sizeof(clocks) / sizeof(clocks[0])) return -LINUX_EINVAL;
    int coarse = id == 5 || id == 6;
    struct timespec value;
    if (coarse && resolution) {
        value = (struct timespec){.tv_nsec = 1000000};
    } else {
        int error = resolution ? clock_getres(clocks[id], &value) : clock_gettime(clocks[id], &value);
        if (error) return -linux_errno_from_posix(errno);
        if (coarse) value.tv_nsec -= value.tv_nsec % 1000000;
    }
    output[0] = value.tv_sec;
    output[1] = value.tv_nsec;
    return 0;
}

// Darwin's signal of each Linux signal below the real-time ones; SIGSTKFLT and SIGPWR have none.
static const int darwin_signals[32] = {
    0, SIGHUP, SIGINT, SIGQUIT, SIGILL, SIGTRAP, SIGABRT, SIGBUS, SIGFPE, SIGKILL, SIGUSR1, SIGSEGV,
    SIGUSR2, SIGPIPE, SIGALRM, SIGTERM, 0, SIGCHLD, SIGCONT, SIGSTOP, SIGTSTP, SIGTTIN, SIGTTOU, SIGURG,
    SIGXCPU, SIGXFSZ, SIGVTALRM, SIGPROF, SIGWINCH, SIGIO, 0, SIGSYS,
};

int darwin_linux_to_darwin_sig(int lsig) {
    return lsig > 0 && lsig < 32 ? darwin_signals[lsig] : 0;
}

int darwin_darwin_to_linux_sig(int dsig) {
    for (int lsig = 1; dsig > 0 && lsig < 32; ++lsig)
        if (darwin_signals[lsig] == dsig) return lsig;
    return 0; // SIGEMT and SIGINFO
}

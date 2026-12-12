#include "record_file.h"
#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

KernelRecording *record_file_map(int fd) {
    void *area = mmap(NULL, sizeof(KernelRecording), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    return area == MAP_FAILED ? NULL : area;
}

static uint64_t ns(clockid_t clock) {
    struct timespec t;
    if (clock_gettime(clock, &t)) return 0;
    return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

int record_file_create(const char *path, unsigned full, unsigned tid, int *fd) {
    int file = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (file < 0) return errno;
    KernelRecording *r = ftruncate(file, sizeof(*r)) ? NULL : record_file_map(file);
    if (!r) {
        int error = errno;
        close(file);
        unlink(path);
        return error;
    }
    r->version = RECORD_VERSION;
    r->size = sizeof(*r);
#ifdef __APPLE__
    // Match host_clock_monotonic_ns, which excludes time spent asleep.
    r->origin = ns(CLOCK_UPTIME_RAW);
#else
    r->origin = ns(CLOCK_MONOTONIC);
#endif
    r->wall = ns(CLOCK_REALTIME);
    r->session = r->wall ^ ((uint64_t)getpid() << 32);
    r->full = full;
    r->filter_tid = tid;
    __atomic_store_n(&r->magic, RECORD_MAGIC, __ATOMIC_RELEASE);
    munmap(r, sizeof(*r));
    *fd = file;
    return 0;
}

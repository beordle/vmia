#define _GNU_SOURCE
#include "checkpoint_s3.h"

#ifdef VMIA_S3
#include "session.h"
#include "../core/mm.h"

#include <fcntl.h>
#include <linux/userfaultfd.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

enum { S3_PAGE_WINDOW = 128 * 1024, S3_CACHE_LIMIT = 2 * 1024 * 1024 };
enum { S3_RELEASE_BATCH = 64 * 1024, S3_RELEASE_DELAY_MS = 2 };
enum { PAGE_EMPTY, PAGE_FETCHING, PAGE_READY, PAGE_INSTALLED };

typedef struct {
    uint64_t start, length, offset, last_fault;
    size_t first_page;
    int direction;
    unsigned run;
} RemoteRegion;

typedef struct {
    RemoteRegion *region;
    uint64_t address;
    size_t index;
    int direction;
    bool lookahead;
} PageFault;

typedef struct { size_t first, count; } PageRange;

static struct {
    int fd;
    size_t page;
    unsigned count, capacity;
    RemoteRegion *regions;
    size_t pages, cached_pages;
    unsigned char *cache, *state;
    LinuxS3Ranges *ranges;
    PageFault pending[LINUX_SESSION_THREADS];
    unsigned pending_count;
    PageRange active[LINUX_S3_PAGE_RANGES];
    PageRange installed;
    int64_t release_at;
    void (*fail)(int);
} pager = {.fd = -1};

static int open_userfaultfd(void) {
    int flags = O_CLOEXEC | O_NONBLOCK;
#ifdef USERFAULTFD_IOC_NEW
    int device = open("/dev/userfaultfd", O_RDWR | O_CLOEXEC);
    if (device >= 0) {
        int fd = ioctl(device, USERFAULTFD_IOC_NEW, flags);
        close(device);
        if (fd >= 0) return fd;
    }
#endif
    // Guest buffers can fault from inside a native syscall as well as in user mode.
    int fd = (int)syscall(SYS_userfaultfd, flags);
    return fd < 0 ? -errno : fd;
}

int linux_s3_pager_prepare(size_t page, unsigned regions) {
    if (!regions) return -EINVAL;
    int fd = open_userfaultfd();
    if (fd < 0) return fd;
    struct uffdio_api api = {.api = UFFD_API};
    if (ioctl(fd, UFFDIO_API, &api)) {
        int error = -errno;
        close(fd);
        return error;
    }
    pager.regions = calloc(regions, sizeof(*pager.regions));
    if (!pager.regions) {
        close(fd);
        return -ENOMEM;
    }
    pager.fd = fd;
    pager.page = page;
    pager.capacity = regions;
    return 0;
}

int linux_s3_pager_map(LinuxMemory *memory, GuestRegion region, uint64_t offset) {
    uint64_t start = region.start.value;
    if (pager.count >= pager.capacity) return -EINVAL;
    if (pager.count) {
        const RemoteRegion *last = &pager.regions[pager.count - 1];
        if (start < last->start + last->length) return -EINVAL;
    }
    int64_t mapped = linux_memory_map(memory, (uint64_t[6]){start, region.size,
        mm_linux_prot_from_perms(region.permissions), MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE},
        -1, NULL, 0, 0);
    if (mapped < 0) return (int)mapped;
    struct uffdio_register registration = {
        .range = {.start = start, .len = region.size}, .mode = UFFDIO_REGISTER_MODE_MISSING,
    };
    if (ioctl(pager.fd, UFFDIO_REGISTER, &registration)) return -errno;
    if (!(registration.ioctls & (UINT64_C(1) << _UFFDIO_COPY))) return -ENOTSUP;
    RemoteRegion *last = pager.count ? &pager.regions[pager.count - 1] : NULL;
    // Adjacent private mappings with adjacent snapshot data can share a read.
    if (last && start == last->start + last->length && offset == last->offset + last->length)
        last->length += region.size;
    else
        pager.regions[pager.count++] = (RemoteRegion){.start = start, .length = region.size,
                                                     .offset = offset, .first_page = pager.pages};
    pager.pages += region.size / pager.page;
    return 0;
}

static RemoteRegion *find_region(uint64_t address) {
    unsigned low = 0, high = pager.count;
    while (low < high) {
        unsigned middle = low + (high - low) / 2;
        RemoteRegion *region = &pager.regions[middle];
        if (address < region->start) high = middle;
        else if (address - region->start >= region->length) low = middle + 1;
        else return region;
    }
    return NULL;
}

static int wake_page(uint64_t address) {
    struct uffdio_range range = {.start = address, .len = pager.page};
    int result;
    do result = ioctl(pager.fd, UFFDIO_WAKE, &range); while (result < 0 && errno == EINTR);
    return result < 0 ? -errno : 0;
}

static int enqueue_fault(uint64_t address) {
    address &= ~((uint64_t)pager.page - 1);
    for (unsigned i = 0; i < pager.pending_count; ++i)
        if (pager.pending[i].address == address) return 0;
    RemoteRegion *region = find_region(address);
    if (!region) return -EFAULT;
    size_t index = region->first_page + (address - region->start) / pager.page;
    // A queued notification can survive COPY waking the other waiters on
    // this page. The installed page stays in the guest's anonymous mapping.
    if (pager.state[index] == PAGE_INSTALLED) return wake_page(address);
    if (pager.pending_count == LINUX_SESSION_THREADS) return -ENOSPC;
    int direction = 0;
    if (region->last_fault) {
        if (address == region->last_fault + pager.page) direction = 1;
        else if (address + pager.page == region->last_fault) direction = -1;
    }
    if (direction != region->direction || !direction) region->run = direction ? 2 : 1;
    else if (region->run < 4) ++region->run;
    region->direction = direction;
    region->last_fault = address;
    pager.pending[pager.pending_count++] = (PageFault){
        region, address, index, direction, region->run >= 4,
    };
    return 0;
}

static int64_t monotonic_ms(void) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now)) return -errno;
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static int release_installed(void) {
    PageRange range = pager.installed;
    int result;
    do result = madvise(pager.cache + range.first * pager.page, range.count * pager.page, MADV_DONTNEED);
    while (result < 0 && errno == EINTR);
    if (result < 0) return -errno;
    pager.cached_pages -= range.count;
    pager.installed = (PageRange){0};
    return 0;
}

static int queue_release(size_t index) {
    PageRange *range = &pager.installed;
    if (range->count && (index + 1 < range->first || index > range->first + range->count)) {
        int error = release_installed();
        if (error) return error;
    }
    if (!range->count) {
        int64_t now = monotonic_ms();
        if (now < 0) return (int)now;
        range->first = index;
        pager.release_at = now + S3_RELEASE_DELAY_MS;
    } else if (index < range->first) {
        range->first = index;
    }
    ++range->count;
    // Release short runs at the deadline, even if the guest becomes idle.
    return range->count * pager.page >= S3_RELEASE_BATCH ? release_installed() : 0;
}

static int resolve_page(const PageFault *fault) {
    unsigned char *source = pager.cache + fault->index * pager.page;
    struct uffdio_copy copy = {
        .src = (uintptr_t)source, .dst = fault->address, .len = pager.page,
    };
    for (;;) {
        if (!ioctl(pager.fd, UFFDIO_COPY, &copy)) break;
        if (errno == EINTR || errno == EAGAIN) continue;
        if (errno == ENOENT) break;
        if (errno != EEXIST) return -errno;
        int error = wake_page(fault->address);
        if (error) return error;
        break;
    }
    // COPY creates an independent anonymous guest page. Keep the offset's
    // installed state and release only the pager's source page.
    pager.state[fault->index] = PAGE_INSTALLED;
    return queue_release(fault->index);
}

static int receive_faults(void) {
    for (;;) {
        struct uffd_msg event;
        ssize_t size = read(pager.fd, &event, sizeof(event));
        if (size < 0 && errno == EINTR) continue;
        if (size < 0 && errno == EAGAIN) return 0;
        if (size != sizeof(event) || event.event != UFFD_EVENT_PAGEFAULT) return -EIO;
        int error = enqueue_fault(event.arg.pagefault.address);
        if (error) return error;
    }
}

static PageRange plan_range(const RemoteRegion *region, size_t page, int direction, bool demand) {
    size_t start = region->first_page, end = start + region->length / pager.page;
    if (page < start || page >= end || pager.state[page] != PAGE_EMPTY) return (PageRange){0};
    size_t budget = S3_CACHE_LIMIT / pager.page;
    size_t room = pager.cached_pages < budget ? budget - pager.cached_pages : 0;
    size_t window = S3_PAGE_WINDOW / pager.page;
    size_t limit = room < window ? room : window;
    // Even a full speculative cache leaves room for one page per demand slot.
    if (!limit && !demand) return (PageRange){0};
    PageRange range = {page, 1};
    while (direction > 0 && range.count < limit && page + range.count < end &&
           pager.state[page + range.count] == PAGE_EMPTY) ++range.count;
    while (direction < 0 && range.count < limit && range.first > start &&
           pager.state[range.first - 1] == PAGE_EMPTY) {
        --range.first;
        ++range.count;
    }
    return range;
}

static int start_range(unsigned slot, const RemoteRegion *region, PageRange range) {
    size_t length = range.count * pager.page;
    uint64_t offset = region->offset + (range.first - region->first_page) * pager.page;
    int error = linux_s3_ranges_start(pager.ranges, slot, pager.cache + range.first * pager.page, length, offset);
    if (error) return error;
    // The cache is indexed by each private payload's unique snapshot offset.
    // In-flight, cached and installed pages stay out of overlapping ranges.
    memset(pager.state + range.first, PAGE_FETCHING, range.count);
    pager.cached_pages += range.count;
    pager.active[slot] = range;
    return 0;
}

static unsigned available_slots(void) {
    unsigned slots = 0;
    for (unsigned i = 0; i < LINUX_S3_PAGE_RANGES; ++i)
        if (!pager.active[i].count) slots |= 1u << i;
    return slots;
}

static int schedule_faults(bool *started) {
    unsigned slots = available_slots();
    PageFault ahead = {0};
    PageRange last = {0};
    for (unsigned i = 0; i < pager.pending_count;) {
        const PageFault *fault = &pager.pending[i];
        if (pager.state[fault->index] == PAGE_READY) {
            int error = resolve_page(fault);
            if (error) return error;
            pager.pending[i] = pager.pending[--pager.pending_count];
            continue;
        }
        if (pager.state[fault->index] == PAGE_EMPTY && slots) {
            unsigned slot = (unsigned)__builtin_ctz(slots);
            PageRange range = plan_range(fault->region, fault->index, fault->direction, true);
            int error = start_range(slot, fault->region, range);
            if (error) return error;
            slots &= ~(1u << slot);
            *started = true;
            if (fault->lookahead) {
                ahead = *fault;
                last = range;
            }
        }
        ++i;
    }
    // Leave one slot for a new demand fault while the read-ahead runs.
    while (ahead.lookahead && (slots & (slots - 1))) {
        size_t next = ahead.direction > 0 ? last.first + last.count : last.first - 1;
        last = plan_range(ahead.region, next, ahead.direction, false);
        if (!last.count) break;
        unsigned slot = (unsigned)__builtin_ctz(slots);
        int error = start_range(slot, ahead.region, last);
        if (error) return error;
        slots &= ~(1u << slot);
    }
    return 0;
}

static void *serve_pages(void *unused) {
    (void)unused;
    (void)pthread_setname_np(pthread_self(), "vmia-s3-pager");
    for (;;) {
        unsigned completed;
        int error = linux_s3_ranges_progress(pager.ranges, &completed);
        if (!error) {
            for (unsigned i = 0; i < LINUX_S3_PAGE_RANGES; ++i) {
                if (!(completed & (1u << i))) continue;
                PageRange range = pager.active[i];
                memset(pager.state + range.first, PAGE_READY, range.count);
                pager.active[i] = (PageRange){0};
            }
            error = receive_faults();
        }
        bool started = false;
        if (!error) error = schedule_faults(&started);
        int timeout = 1000;
        if (!error && pager.installed.count) {
            int64_t now = monotonic_ms();
            if (now < 0) error = (int)now;
            else if (now >= pager.release_at) error = release_installed();
            else timeout = (int)(pager.release_at - now);
        }
        if (!error && !started) error = linux_s3_ranges_wait(pager.ranges, pager.fd, timeout);
        if (error) {
            pager.fail(error);
            return NULL;
        }
    }
}

int linux_s3_pager_start(void (*on_error)(int)) {
    if (!pager.count) return 0;
    size_t size = pager.pages * pager.page;
    pager.cache = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (pager.cache == MAP_FAILED) return -errno;
    pager.state = calloc(pager.pages, 1);
    pager.ranges = pager.state ? linux_s3_ranges_open() : NULL;
    int error = ENOMEM;
    pager.fail = on_error;
    pthread_t thread;
    if (pager.ranges) error = pthread_create(&thread, NULL, serve_pages, NULL);
    if (!error) {
        (void)pthread_detach(thread);
        return 0;
    }
    if (pager.ranges) linux_s3_ranges_close(pager.ranges);
    free(pager.state);
    munmap(pager.cache, size);
    return -error;
}
#endif

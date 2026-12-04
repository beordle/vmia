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
#include <unistd.h>

enum { S3_PAGE_WINDOW = 128 * 1024 };
enum { PAGE_EMPTY, PAGE_FETCHING, PAGE_READY };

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
    size_t pages;
    unsigned char *cache, *state;
    LinuxS3Ranges *ranges;
    PageFault pending[LINUX_SESSION_THREADS];
    unsigned pending_count;
    PageRange active[LINUX_S3_PAGE_RANGES];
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

static int enqueue_fault(uint64_t address) {
    address &= ~((uint64_t)pager.page - 1);
    for (unsigned i = 0; i < pager.pending_count; ++i)
        if (pager.pending[i].address == address) return 0;
    if (pager.pending_count == LINUX_SESSION_THREADS) return -ENOSPC;
    RemoteRegion *region = find_region(address);
    if (!region) return -EFAULT;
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
        region, address, region->first_page + (address - region->start) / pager.page,
        direction, region->run >= 4,
    };
    return 0;
}

static int resolve_page(const PageFault *fault) {
    struct uffdio_copy copy = {
        .src = (uintptr_t)(pager.cache + fault->index * pager.page),
        .dst = fault->address, .len = pager.page,
    };
    for (;;) {
        if (!ioctl(pager.fd, UFFDIO_COPY, &copy)) return 0;
        if (errno == EINTR || errno == EAGAIN) continue;
        // A concurrent mapping change or another resolved fault may have won.
        if (errno == ENOENT || errno == EEXIST) return 0;
        return -errno;
    }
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

static PageRange plan_range(const RemoteRegion *region, size_t page, int direction) {
    size_t start = region->first_page, end = start + region->length / pager.page;
    if (page < start || page >= end || pager.state[page] != PAGE_EMPTY) return (PageRange){0};
    PageRange range = {page, 1};
    size_t limit = S3_PAGE_WINDOW / pager.page;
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
    // Both in-flight and completed pages stay out of later overlapping ranges.
    memset(pager.state + range.first, PAGE_FETCHING, range.count);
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
            PageRange range = plan_range(fault->region, fault->index, fault->direction);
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
        last = plan_range(ahead.region, next, ahead.direction);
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
        if (!error && !started) error = linux_s3_ranges_wait(pager.ranges, pager.fd);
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

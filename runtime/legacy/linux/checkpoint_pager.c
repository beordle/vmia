#define _GNU_SOURCE
#include "checkpoint_s3.h"

#ifdef VMIA_S3
#include "../core/mm.h"

#include <fcntl.h>
#include <linux/userfaultfd.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

enum { S3_PAGE_WINDOW = 128 * 1024 };

typedef struct {
    uint64_t start, length, offset, last_fault;
} RemoteRegion;

static struct {
    int fd;
    size_t page;
    unsigned count, capacity;
    RemoteRegion *regions;
    unsigned char *buffer;
    size_t window_capacity, window_length;
    uint64_t window_start;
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
    pager.regions[pager.count++] = (RemoteRegion){.start = start, .length = region.size, .offset = offset};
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

static int read_page(RemoteRegion *region, uint64_t address, uintptr_t *source) {
    size_t page = pager.page;
    uint64_t prior = region->last_fault;
    region->last_fault = address;
    if (address >= pager.window_start && address - pager.window_start < pager.window_length) {
        *source = (uintptr_t)(pager.buffer + (address - pager.window_start));
        return 0;
    }

    uint64_t start = address;
    size_t length = page;
    if (prior && address == prior + page) {
        uint64_t available = region->length - (address - region->start);
        length = available < pager.window_capacity ? (size_t)available : pager.window_capacity;
    } else if (prior && address + page == prior) {
        uint64_t available = (address - region->start) + page;
        length = available < pager.window_capacity ? (size_t)available : pager.window_capacity;
        start = address - (length - page);
    }

    // Keep the window across unrelated single-page faults. Pages in the window
    // are copied into guest memory only when the guest actually faults on them.
    unsigned char *buffer = length > page ? pager.buffer : pager.buffer + pager.window_capacity;
    int error = linux_s3_read(buffer, length, region->offset + (start - region->start), true);
    if (error) return error;
    if (length > page) {
        pager.window_start = start;
        pager.window_length = length;
    }
    *source = (uintptr_t)(buffer + (address - start));
    return 0;
}

static int resolve_page(uint64_t address) {
    address &= ~((uint64_t)pager.page - 1);
    RemoteRegion *region = find_region(address);
    if (!region) return -EFAULT;
    uintptr_t source;
    int error = read_page(region, address, &source);
    if (error) return error;
    struct uffdio_copy copy = {
        .src = source, .dst = address, .len = pager.page,
    };
    for (;;) {
        if (!ioctl(pager.fd, UFFDIO_COPY, &copy)) return 0;
        if (errno == EINTR || errno == EAGAIN) continue;
        // A concurrent mapping change or another resolved fault may have won.
        if (errno == ENOENT || errno == EEXIST) return 0;
        return -errno;
    }
}

static void *serve_pages(void *unused) {
    (void)unused;
    (void)pthread_setname_np(pthread_self(), "vmia-s3-pager");
    struct pollfd ready = {.fd = pager.fd, .events = POLLIN};
    for (;;) {
        int available = poll(&ready, 1, -1);
        if (available < 0 && errno == EINTR) continue;
        if (available < 0 || !(ready.revents & POLLIN)) {
            pager.fail(available < 0 ? -errno : -EIO);
            return NULL;
        }
        struct uffd_msg event;
        ssize_t size = read(pager.fd, &event, sizeof(event));
        if (size < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        int error = size == sizeof(event) && event.event == UFFD_EVENT_PAGEFAULT ?
            resolve_page(event.arg.pagefault.address) : -EIO;
        if (error) {
            pager.fail(error);
            return NULL;
        }
    }
}

int linux_s3_pager_start(void (*on_error)(int)) {
    if (!pager.count) return 0;
    pager.window_capacity = pager.page < S3_PAGE_WINDOW ? S3_PAGE_WINDOW : pager.page;
    size_t buffer_size = pager.window_capacity + pager.page;
    pager.buffer = mmap(NULL, buffer_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (pager.buffer == MAP_FAILED) return -errno;
    pager.fail = on_error;
    pthread_t thread;
    int error = pthread_create(&thread, NULL, serve_pages, NULL);
    if (error) {
        munmap(pager.buffer, buffer_size);
        return -error;
    }
    (void)pthread_detach(thread);
    return 0;
}
#endif

#include "host/linux/snapshot_lazy.h"

#include "core/linux_errno.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/userfaultfd.h>
#include <poll.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

static int open_userfaultfd(void) {
#ifdef __NR_userfaultfd
    // Require kernel-mode fault handling (omit UFFD_USER_MODE_ONLY) so host syscalls touching
    // guest memory wait transparently instead of returning EFAULT.
    int fd = (int)syscall(__NR_userfaultfd, (long)(O_CLOEXEC | O_NONBLOCK));
    if (fd < 0) {
        fd = open("/dev/userfaultfd", O_RDWR | O_CLOEXEC);
        if (fd >= 0) {
            int flags = fcntl(fd, F_GETFL, 0);
            if (flags >= 0) (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        }
    }
    if (fd < 0) return -1;
    struct uffdio_api api;
    memset(&api, 0, sizeof(api));
    api.api = UFFD_API;
    if (ioctl(fd, UFFDIO_API, &api) != 0 || !(api.ioctls & ((uint64_t)1 << _UFFDIO_REGISTER))) {
        close(fd);
        return -1;
    }
    return fd;
#else
    return -1;
#endif
}

static int uffd_prot_from_guest(unsigned perms) {
    int prot = PROT_NONE;
    if (perms & GUEST_READ) prot |= PROT_READ;
    if (perms & GUEST_WRITE) prot |= PROT_WRITE;
    // Guest memory is never host-executable by default (host/linux/memory.c);
    // --debug shadow-hybrid grants PROT_EXEC only after baseline scanning.
    return prot;
}

static int linux_uffd_arm(void *ctx, uint64_t start, size_t length, int shared) {
    LinuxSnapshotLazyHost *host = ctx;
    // MADV_DONTNEED is a no-op on MAP_SHARED and UFFDIO_REGISTER_MODE_MISSING does not work on
    // regular-file shared mappings; fall back to PROT_NONE arming for shared regions.
    if (shared) {
        void *addr = guest_memory_data(host->posix.memory, start);
        return mprotect(addr, length, PROT_NONE) == 0 ? 0 : -LINUX_EACCES;
    }
    void *addr = guest_memory_data(host->posix.memory, start);
    // Ensure pages are not yet faulted in so UFFDIO_COPY can populate them atomically.
    (void)madvise(addr, length, MADV_DONTNEED);
    struct uffdio_register reg;
    memset(&reg, 0, sizeof(reg));
    reg.range.start = (uint64_t)(uintptr_t)addr;
    reg.range.len = (uint64_t)length;
    reg.mode = UFFDIO_REGISTER_MODE_MISSING;
    if (ioctl(host->uffd, UFFDIO_REGISTER, &reg) != 0) return -LINUX_EIO;
    return 0;
}

static int linux_uffd_fill(void *ctx, uint64_t start, size_t length, const void *data,
                           unsigned perms, int shared) {
    LinuxSnapshotLazyHost *host = ctx;
    void *addr = guest_memory_data(host->posix.memory, start);
    int prot = uffd_prot_from_guest(perms);
    if (shared) {
        if (mprotect(addr, length, PROT_READ | PROT_WRITE) != 0) return -LINUX_EACCES;
        memcpy(addr, data, length);
        if (prot != (PROT_READ | PROT_WRITE) && mprotect(addr, length, prot) != 0) return -LINUX_EACCES;
        return 0;
    }
    struct uffdio_copy cp;
    memset(&cp, 0, sizeof(cp));
    cp.dst = (uint64_t)(uintptr_t)addr;
    cp.src = (uint64_t)(uintptr_t)data;
    cp.len = (uint64_t)length;
    cp.mode = 0;
    if (ioctl(host->uffd, UFFDIO_COPY, &cp) != 0) {
        if (errno != EEXIST) return -LINUX_EIO;
    }
    if (prot != (PROT_READ | PROT_WRITE)) {
        if (mprotect(addr, length, prot) != 0) return -LINUX_EACCES;
    }
    return 0;
}

static void linux_uffd_unarm(void *ctx, uint64_t start, size_t length, unsigned perms, int shared) {
    LinuxSnapshotLazyHost *host = ctx;
    void *addr = guest_memory_data(host->posix.memory, start);
    if (shared) {
        (void)mprotect(addr, length, uffd_prot_from_guest(perms));
        return;
    }
    struct uffdio_range range = {
        .start = (uint64_t)(uintptr_t)addr,
        .len = (uint64_t)length,
    };
    (void)ioctl(host->uffd, UFFDIO_UNREGISTER, &range);
}

static void *linux_uffd_service(void *arg) {
    LinuxSnapshotLazyHost *host = arg;
    for (;;) {
        struct pollfd pfds[2] = {
            {.fd = host->uffd, .events = POLLIN},
            {.fd = host->wake_pipe[0], .events = POLLIN},
        };
        int timeout_ms = (host->posix.background_fetch && snapshot_lazy_active(host->posix.lazy)) ? 0 : -1;
        int ready = poll(pfds, 2, timeout_ms);
        if (ready < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (ready > 0 && (pfds[1].revents & POLLIN)) break;
        if (ready > 0 && (pfds[0].revents & POLLIN)) {
            struct uffd_msg msg;
            ssize_t n = read(host->uffd, &msg, sizeof(msg));
            if (n == (ssize_t)sizeof(msg) && msg.event == UFFD_EVENT_PAGEFAULT) {
                uint64_t host_addr = (uint64_t)msg.arg.pagefault.address;
                uint64_t guest_addr = host_addr;
                const GuestMemory *mem = host->posix.memory;
                if (mem && mem->window && !mem->window->delta && !mem->window->slot &&
                    host_addr >= mem->window->base)
                    guest_addr = host_addr - mem->window->base;
                int r = snapshot_lazy_fault(host->posix.lazy, guest_addr);
                if (r == 0) {
                    // Page was already dropped/unregistered or zero-filled: resolve with ZEROPAGE
                    // (fallback WAKE) so the faulting thread never hangs forever in kernel space.
                    size_t page = (mem && mem->page_size) ? mem->page_size : 4096u;
                    uint64_t page_start = host_addr & ~(uint64_t)(page - 1);
                    struct uffdio_zeropage zp;
                    memset(&zp, 0, sizeof(zp));
                    zp.range.start = page_start;
                    zp.range.len = page;
                    if (ioctl(host->uffd, UFFDIO_ZEROPAGE, &zp) != 0) {
                        struct uffdio_range wr = {.start = page_start, .len = page};
                        (void)ioctl(host->uffd, UFFDIO_WAKE, &wr);
                    }
                }
            }
            continue;
        }
        if (host->posix.background_fetch && snapshot_lazy_active(host->posix.lazy)) {
            if (snapshot_lazy_step(host->posix.lazy) <= 0) host->posix.background_fetch = 0;
        }
    }
    return NULL;
}

int linux_snapshot_lazy_host_init(LinuxSnapshotLazyHost *host, const GuestMemory *memory,
                                  SnapshotLazyOps *ops) {
    if (!host || !memory || !ops) return -LINUX_EINVAL;
    memset(host, 0, sizeof(*host));
    host->uffd = -1;
    host->wake_pipe[0] = host->wake_pipe[1] = -1;

    int err = posix_snapshot_lazy_host_init(&host->posix, memory, ops);
    if (err) return err;

    int uffd = open_userfaultfd();
    if (uffd >= 0 && pipe(host->wake_pipe) == 0) {
        (void)fcntl(host->wake_pipe[0], F_SETFD, FD_CLOEXEC);
        (void)fcntl(host->wake_pipe[1], F_SETFD, FD_CLOEXEC);
        host->uffd = uffd;
        host->use_uffd = 1;
        // Override arm/fill/unarm with userfaultfd ops (lock/unlock/wait/wake/fatal reuse posix).
        ops->arm = linux_uffd_arm;
        ops->fill = linux_uffd_fill;
        ops->unarm = linux_uffd_unarm;
    } else if (uffd >= 0) {
        close(uffd);
    }
    return 0;
}

int linux_snapshot_lazy_start(LinuxSnapshotLazyHost *host, SnapshotLazy *lazy, int background_fetch) {
    if (!host || !lazy) return -LINUX_EINVAL;
    if (!host->use_uffd) return posix_snapshot_lazy_start(&host->posix, lazy, background_fetch);
    if (host->uffd_running) return 0;
    host->posix.lazy = lazy;
    host->posix.background_fetch = background_fetch ? 1 : 0;
    if (pthread_create(&host->uffd_thread, NULL, linux_uffd_service, host) != 0) return -LINUX_EAGAIN;
    host->uffd_running = 1;
    return 0;
}

void linux_snapshot_lazy_stop(LinuxSnapshotLazyHost *host) {
    if (!host) return;
    if (!host->use_uffd) {
        posix_snapshot_lazy_stop(&host->posix);
        return;
    }
    if (!host->uffd_running) return;
    if (host->posix.lazy) snapshot_lazy_stop(host->posix.lazy);
    char byte = 1;
    // The fault thread wakes on this byte, and the join below waits for it: a write a signal
    // interrupts is made again.
    while (write(host->wake_pipe[1], &byte, 1) < 0 && errno == EINTR) {
    }
    pthread_join(host->uffd_thread, NULL);
    host->uffd_running = 0;
}

void linux_snapshot_lazy_host_destroy(LinuxSnapshotLazyHost *host) {
    if (!host) return;
    linux_snapshot_lazy_stop(host);
    if (host->uffd >= 0) {
        close(host->uffd);
        host->uffd = -1;
    }
    for (int i = 0; i < 2; ++i) {
        if (host->wake_pipe[i] >= 0) close(host->wake_pipe[i]);
        host->wake_pipe[i] = -1;
    }
    posix_snapshot_lazy_host_destroy(&host->posix);
}

int linux_snapshot_lazy_fault(LinuxSnapshotLazyHost *host, uint64_t fault_addr, LinuxLazyRetry *retry) {
    if (!host || host->use_uffd || !host->posix.lazy) return 0;
    if (!retry) return posix_snapshot_lazy_fault(&host->posix, fault_addr);

    // Sample before the RPC. The pager can finish the last chunk before
    // signal delivery or while the request waits in the pipe. Only the first
    // synchronous fault on this thread after drain can still be in flight.
    int drained = !snapshot_lazy_active(host->posix.lazy);
    if (drained && retry->drained) return 0;
    retry->drained = drained;
    int filled = posix_snapshot_lazy_fault(&host->posix, fault_addr);
    if (filled < 0) return filled;
    if (!filled) {
        // READY alone does not imply permission. If the instruction faults
        // again, let the write watch or normal guest fault handler decide.
        if (retry->retried && retry->address == fault_addr) return 0;
        if (posix_snapshot_lazy_chunk_ready(&host->posix, fault_addr) != 1) return 0;
    }
    retry->address = fault_addr;
    retry->retried = 1;
    return 1;
}

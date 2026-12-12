#include "host/posix/snapshot_lazy.h"

#include "core/linux_errno.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/vm_map.h>
#endif

void posix_snapshot_sleep_1ms(void) {
    struct timespec ts = {.tv_sec = 0, .tv_nsec = 1000000};
    nanosleep(&ts, NULL);
}

// ---- Local file SnapshotSource (pread) ----------------------------------------------------------

static int file_source_read(void *context, uint64_t offset, size_t length, void *out) {
    const PosixSnapshotFileSource *src = context;
    if (!src || src->fd < 0 || offset > src->size || length > src->size - offset) return -LINUX_EINVAL;
    unsigned char *dst = (unsigned char *)out;
    size_t done = 0;
    while (done < length) {
        ssize_t n = pread(src->fd, dst + done, length - done, (off_t)(offset + done));
        if (n < 0) {
            if (errno == EINTR) continue;
            return -LINUX_EIO;
        }
        if (n == 0) return -LINUX_EIO;
        done += (size_t)n;
    }
    return 0;
}

int posix_snapshot_source_file_init(SnapshotSource *source, PosixSnapshotFileSource *backing, int fd) {
    if (!source || !backing || fd < 0) return -LINUX_EINVAL;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 0) return -LINUX_EINVAL;
    backing->fd = fd;
    backing->size = (uint64_t)st.st_size;
    source->size = backing->size;
    source->read = file_source_read;
    source->context = backing;
    return 0;
}

// ---- Protection & atomic fill helpers -----------------------------------------------------------

static int host_prot_from_guest(unsigned perms) {
    int prot = PROT_NONE;
    if (perms & GUEST_READ) prot |= PROT_READ;
    if (perms & GUEST_WRITE) prot |= PROT_WRITE;
#ifndef __APPLE__
    // On macOS, guest memory is shadow-translated and never directly executed;
    // requesting PROT_EXEC on anonymous pages triggers AMFI CS_KILL (SIGKILL) on arm64.
    if (perms & GUEST_EXEC) prot |= PROT_EXEC;
#endif
    return prot;
}

static int is_forked_child(const PosixSnapshotLazyHost *host) {
    return host->service_pid != 0 && host->service_pid != getpid();
}

static void posix_lazy_lock(void *ctx) {
    PosixSnapshotLazyHost *host = ctx;
    if (is_forked_child(host)) return;
    pthread_mutex_lock(&host->lock);
}

static void posix_lazy_unlock(void *ctx) {
    PosixSnapshotLazyHost *host = ctx;
    if (is_forked_child(host)) return;
    pthread_mutex_unlock(&host->lock);
}

static void posix_lazy_wait(void *ctx) {
    PosixSnapshotLazyHost *host = ctx;
    if (is_forked_child(host)) return;
    pthread_cond_wait(&host->cond, &host->lock);
}

static void posix_lazy_wake(void *ctx) {
    PosixSnapshotLazyHost *host = ctx;
    if (is_forked_child(host)) return;
    pthread_cond_broadcast(&host->cond);
}

static int posix_lazy_arm(void *ctx, uint64_t start, size_t length, int shared) {
    (void)shared;
    PosixSnapshotLazyHost *host = ctx;
    size_t done = 0;
    while (done < length) {
        size_t piece = guest_memory_piece(host->memory, start + done, length - done);
        if (!piece) return -LINUX_EFAULT;
        void *addr = guest_memory_data(host->memory, start + done);
        if (mprotect(addr, piece, PROT_NONE) != 0) return -LINUX_EACCES;
        done += piece;
    }
    return 0;
}

static int apply_final_prot(void *addr, size_t length, int final_prot) {
    if (mprotect(addr, length, final_prot) == 0) return 0;
    // Shadow-translated guest address spaces (e.g. macOS Rosetta) reserve guest memory without
    // VM_PROT_EXECUTE; guest code is only read by the translator and never executed directly.
    if ((final_prot & PROT_EXEC) && mprotect(addr, length, final_prot & ~PROT_EXEC) == 0) return 0;
    return -LINUX_EACCES;
}

// Writes `data` into a currently PROT_NONE range [addr, addr + length) without exposing half-filled
// bytes to other threads whenever the OS provides a second writable view.
static int write_into_protected(PosixSnapshotLazyHost *host, void *addr, size_t length,
                                const void *data, int final_prot) {
#ifdef __linux__
    if (host->mem_fd >= 0 && !is_forked_child(host)) {
        const unsigned char *src = (const unsigned char *)data;
        size_t done = 0;
        uintptr_t base = (uintptr_t)addr;
        int ok = 1;
        while (done < length) {
            ssize_t n = pwrite(host->mem_fd, src + done, length - done, (off_t)(base + done));
            if (n < 0) {
                if (errno == EINTR) continue;
                ok = 0;
                break;
            }
            if (n == 0) {
                ok = 0;
                break;
            }
            done += (size_t)n;
        }
        if (ok) {
            return apply_final_prot(addr, length, final_prot);
        }
    }
#elif defined(__APPLE__)
    (void)host;
    // Remap a temporary writable second view while the guest view remains PROT_NONE.
    vm_address_t alias = 0;
    vm_prot_t cur_prot = VM_PROT_NONE;
    vm_prot_t max_prot = VM_PROT_NONE;
    kern_return_t kr = vm_remap(mach_task_self(), &alias, (vm_size_t)length, 0,
                                VM_FLAGS_ANYWHERE, mach_task_self(), (vm_address_t)addr,
                                FALSE, &cur_prot, &max_prot, VM_INHERIT_NONE);
    if (kr == KERN_SUCCESS) {
        if (vm_protect(mach_task_self(), alias, (vm_size_t)length, FALSE,
                       VM_PROT_READ | VM_PROT_WRITE) == KERN_SUCCESS) {
            memcpy((void *)alias, data, length);
            vm_deallocate(mach_task_self(), alias, (vm_size_t)length);
            return apply_final_prot(addr, length, final_prot);
        }
        vm_deallocate(mach_task_self(), alias, (vm_size_t)length);
    }
#else
    (void)host;
#endif
    // Portable fallback: temporarily open RW, copy, then set final protection.
    if (mprotect(addr, length, PROT_READ | PROT_WRITE) != 0) return -LINUX_EACCES;
    memcpy(addr, data, length);
    return apply_final_prot(addr, length, final_prot);
}

static int posix_lazy_fill(void *ctx, uint64_t start, size_t length, const void *data,
                           unsigned perms, int shared) {
    (void)shared;
    PosixSnapshotLazyHost *host = ctx;
    int final_prot = host_prot_from_guest(perms);
    size_t done = 0;
    while (done < length) {
        size_t piece = guest_memory_piece(host->memory, start + done, length - done);
        if (!piece) return -LINUX_EFAULT;
        void *addr = guest_memory_data(host->memory, start + done);
        int err = write_into_protected(host, addr, piece, (const unsigned char *)data + done, final_prot);
        if (err) return err;
        done += piece;
    }
    return 0;
}

static void posix_lazy_unarm(void *ctx, uint64_t start, size_t length, unsigned perms, int shared) {
    (void)shared;
    PosixSnapshotLazyHost *host = ctx;
    int final_prot = host_prot_from_guest(perms);
    size_t done = 0;
    while (done < length) {
        size_t piece = guest_memory_piece(host->memory, start + done, length - done);
        if (!piece) break;
        void *addr = guest_memory_data(host->memory, start + done);
        (void)apply_final_prot(addr, piece, final_prot);
        done += piece;
    }
}

static void posix_lazy_fatal(void *ctx, uint64_t address, const char *reason) {
    (void)address;
    PosixSnapshotLazyHost *host = ctx;
    host->last_fatal = 1;
    snprintf(host->fatal_message, sizeof(host->fatal_message), "%s", reason ? reason : "lazy restore failed");
    if (host->fatal_exit) {
        fprintf(stderr, "vmia: %s\n", host->fatal_message);
        _exit(125);
    }
}

// ---- Pager service thread & async-signal-safe fault bridge --------------------------------------

typedef struct {
    uint64_t addr;
    int32_t kind; // 0 = fault, 1 = stop
    int32_t pad;
} FaultRequest;

static int read_full(int fd, void *buf, size_t len) {
    unsigned char *p = (unsigned char *)buf;
    size_t done = 0;
    while (done < len) {
        ssize_t n = read(fd, p + done, len - done);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        done += (size_t)n;
    }
    return 0;
}

static int write_full(int fd, const void *buf, size_t len) {
    const unsigned char *p = (const unsigned char *)buf;
    size_t done = 0;
    while (done < len) {
        ssize_t n = write(fd, p + done, len - done);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        done += (size_t)n;
    }
    return 0;
}

static void *pager_service_main(void *arg) {
    PosixSnapshotLazyHost *host = arg;
    for (;;) {
        struct pollfd pfd = {.fd = host->req_pipe[0], .events = POLLIN};
        int timeout_ms = (host->background_fetch && snapshot_lazy_active(host->lazy)) ? 0 : -1;
        int ready = poll(&pfd, 1, timeout_ms);
        if (ready < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (ready > 0 && (pfd.revents & POLLIN)) {
            FaultRequest req;
            if (read_full(host->req_pipe[0], &req, sizeof(req)) != 0) break;
            if (req.kind == 1) break;
            int32_t reply = req.kind == 2
                                ? (int32_t)snapshot_lazy_chunk_ready(host->lazy, req.addr)
                                : (int32_t)snapshot_lazy_fault(host->lazy, req.addr);
            if (write_full(host->ack_pipe[1], &reply, sizeof(reply)) != 0) break;
            continue;
        }
        if (host->background_fetch && snapshot_lazy_active(host->lazy)) {
            int step = snapshot_lazy_step(host->lazy);
            if (step <= 0) {
                // Nothing left or fatal error; sleep until a request/stop arrives.
                host->background_fetch = 0;
            }
        }
    }
    return NULL;
}

int posix_snapshot_lazy_host_init(PosixSnapshotLazyHost *host, const GuestMemory *memory,
                                  SnapshotLazyOps *ops) {
    if (!host || !memory || !ops) return -LINUX_EINVAL;
    memset(host, 0, sizeof(*host));
    host->memory = memory;
    host->mem_fd = -1;
    host->req_pipe[0] = host->req_pipe[1] = -1;
    host->ack_pipe[0] = host->ack_pipe[1] = -1;
    atomic_flag_clear(&host->pipe_lock);
    host->fatal_exit = 1;

    if (pthread_mutex_init(&host->lock, NULL) != 0) return -LINUX_ENOMEM;
    if (pthread_cond_init(&host->cond, NULL) != 0) {
        pthread_mutex_destroy(&host->lock);
        return -LINUX_ENOMEM;
    }

    if (pipe(host->req_pipe) != 0 || pipe(host->ack_pipe) != 0) {
        posix_snapshot_lazy_host_destroy(host);
        return -LINUX_EMFILE;
    }
    for (int i = 0; i < 2; ++i) {
        (void)fcntl(host->req_pipe[i], F_SETFD, FD_CLOEXEC);
        (void)fcntl(host->ack_pipe[i], F_SETFD, FD_CLOEXEC);
    }

#ifdef __linux__
    host->mem_fd = open("/proc/self/mem", O_WRONLY | O_CLOEXEC);
#endif

    memset(ops, 0, sizeof(*ops));
    ops->lock = posix_lazy_lock;
    ops->unlock = posix_lazy_unlock;
    ops->wait = posix_lazy_wait;
    ops->wake = posix_lazy_wake;
    ops->arm = posix_lazy_arm;
    ops->fill = posix_lazy_fill;
    ops->unarm = posix_lazy_unarm;
    ops->fatal = posix_lazy_fatal;
    return 0;
}

int posix_snapshot_lazy_start(PosixSnapshotLazyHost *host, SnapshotLazy *lazy, int background_fetch) {
    if (!host || !lazy) return -LINUX_EINVAL;
    if (host->service_running) return 0;
    host->lazy = lazy;
    host->background_fetch = background_fetch ? 1 : 0;
    host->service_pid = getpid();
    if (pthread_create(&host->service, NULL, pager_service_main, host) != 0) return -LINUX_EAGAIN;
    host->service_running = 1;
    return 0;
}

void posix_snapshot_lazy_stop(PosixSnapshotLazyHost *host) {
    if (!host || !host->service_running) return;
    if (is_forked_child(host)) {
        host->service_running = 0;
        return;
    }
    if (host->lazy) snapshot_lazy_stop(host->lazy);
    FaultRequest stop_req = {.addr = 0, .kind = 1, .pad = 0};
    (void)write_full(host->req_pipe[1], &stop_req, sizeof(stop_req));
    pthread_join(host->service, NULL);
    host->service_running = 0;
}

void posix_snapshot_lazy_host_destroy(PosixSnapshotLazyHost *host) {
    if (!host) return;
    posix_snapshot_lazy_stop(host);
    if (host->mem_fd >= 0) {
        close(host->mem_fd);
        host->mem_fd = -1;
    }
    for (int i = 0; i < 2; ++i) {
        if (host->req_pipe[i] >= 0) close(host->req_pipe[i]);
        if (host->ack_pipe[i] >= 0) close(host->ack_pipe[i]);
        host->req_pipe[i] = host->ack_pipe[i] = -1;
    }
    pthread_cond_destroy(&host->cond);
    pthread_mutex_destroy(&host->lock);
}

static int posix_lazy_pipe_rpc(PosixSnapshotLazyHost *host, uint64_t fault_addr, uint32_t kind) {
    while (atomic_flag_test_and_set_explicit(&host->pipe_lock, memory_order_acquire)) {}
    FaultRequest req = {.addr = fault_addr, .kind = kind, .pad = 0};
    int32_t reply = -LINUX_EIO;
    if (write_full(host->req_pipe[1], &req, sizeof(req)) == 0 &&
        read_full(host->ack_pipe[0], &reply, sizeof(reply)) != 0)
        reply = -LINUX_EIO;
    atomic_flag_clear_explicit(&host->pipe_lock, memory_order_release);
    return (int)reply;
}

int posix_snapshot_lazy_fault(PosixSnapshotLazyHost *host, uint64_t fault_addr) {
    if (!host || !host->lazy || !snapshot_lazy_active(host->lazy)) return 0;
    if (!host->service_running || is_forked_child(host)) return snapshot_lazy_fault(host->lazy, fault_addr);
    return posix_lazy_pipe_rpc(host, fault_addr, 0);
}

int posix_snapshot_lazy_chunk_ready(PosixSnapshotLazyHost *host, uint64_t fault_addr) {
    if (!host || !host->lazy) return 0;
    if (!host->service_running || is_forked_child(host)) return snapshot_lazy_chunk_ready(host->lazy, fault_addr);
    return posix_lazy_pipe_rpc(host, fault_addr, 2);
}

// The macOS x86-64 worker's part of perf events (host/darwin/perf.h): the primitives core/perf/perf.c
// asks of a host whose processes have no instance.

#include "perf.h"
#include "host_wake.h"
#include "signal_mailbox.h"
#include "signal_mailbox_internal.h"
#include "core/errno_map.h"

#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

static KernelPerf perf;
static KernelWake wake;
static _Atomic uint32_t ring_names;

// The records' lock: a word that holds its holder's pid, which another process takes over once
// that process is gone (a worker killed while holding it). Never held across a host call but
// this one's look at a holder's life.
static void lock_word(void *context, _Atomic uint32_t *word) {
    (void)context;
    uint32_t self = (uint32_t)getpid();
    for (unsigned spins = 1;; ++spins) {
        uint32_t holder = 0;
        if (atomic_compare_exchange_weak(word, &holder, self)) return;
        if (holder && holder != self && !(spins % 1024) && kill((pid_t)holder, 0) < 0 && errno == ESRCH &&
            atomic_compare_exchange_strong(word, &holder, self))
            return;
        if (!(spins % 64)) sched_yield();
    }
}

static void unlock_word(void *context, _Atomic uint32_t *word) {
    (void)context;
    atomic_store(word, 0);
}

// The worker's guest pids are its host pids.
static int32_t self(void *context) {
    (void)context;
    return (int32_t)getpid();
}

// The facts of thread `tid` from the family's mailbox, which keeps each member's credentials and
// dumpable state.
static int target(void *context, int32_t tid, KernelPerfTarget *out) {
    (void)context;
    darwin_mailbox_lock();
    const DarwinMailboxMember *member = darwin_mailbox_member(tid);
    if (member) *out = (KernelPerfTarget){.pid = member->pid, .dumpable = member->dumpable, .cred = member->credentials};
    darwin_mailbox_unlock();
    return member ? 0 : -LINUX_ESRCH;
}

static void ring_name(int64_t id, char name[32]) { snprintf(name, 32, "/vmia-perf.%llx", (unsigned long long)id); }

static int ring_open_name(int64_t id, int flags, int64_t *handle) {
    char name[32];
    ring_name(id, name);
    int fd = shm_open(name, O_RDWR | flags, 0600);
    if (fd < 0) return -linux_errno_from_posix(errno);
    if (fcntl(fd, F_SETFD, FD_CLOEXEC)) {
        int error = errno;
        close(fd);
        return -linux_errno_from_posix(error);
    }
    *handle = fd;
    return 0;
}

// A ring is shared memory named by the process that made it and a count of its own: any worker
// of the family opens it by that name, until the event goes (ring_release).
static int ring_create(void *context, uint64_t length, int64_t *handle, int64_t *id) {
    (void)context;
    if (length > (uint64_t)INT64_MAX) return -LINUX_EINVAL;
    *id = ((int64_t)getpid() << 24) | (atomic_fetch_add(&ring_names, 1) & 0xffffff);
    int error = ring_open_name(*id, O_CREAT | O_EXCL, handle);
    if (error) return error;
    if (ftruncate((int)*handle, (off_t)length)) {
        error = -linux_errno_from_posix(errno);
        close((int)*handle);
        char name[32];
        ring_name(*id, name);
        shm_unlink(name);
    }
    return error;
}

static int ring_open(void *context, int64_t id, int64_t *handle) {
    (void)context;
    return ring_open_name(id, 0, handle);
}

static void ring_release(void *context, int64_t id) {
    (void)context;
    char name[32];
    ring_name(id, name);
    shm_unlink(name);
}

static const KernelPerfHost host = {
    .lock = lock_word, .unlock = unlock_word, .self = self, .target = target,
    .ring_create = ring_create, .ring_open = ring_open, .ring_release = ring_release,
};

void darwin_perf_init(KernelProcess *process) {
    KernelPerfGate *gate;
    DarwinPerfArea *area;
    darwin_signal_mailbox_perf(&gate, &area);
    kernel_wake_init(&wake, &area->wake, NULL, darwin_wake_host(), NULL);
    kernel_wake_set_self(&wake, (int32_t)getpid(), getpid());
    kernel_perf_attach(&perf, gate, &area->records, &host, NULL, NULL, &wake);
    process->perf = &perf;
}

void darwin_perf_forked(void) {
    kernel_wake_forked(&wake);
    kernel_wake_set_self(&wake, (int32_t)getpid(), getpid());
    kernel_perf_forked(&perf);
}

void darwin_perf_process_gone(int32_t pid) {
    kernel_perf_process_gone(&perf, pid);
    kernel_wake_process_gone(wake.area, pid);
}

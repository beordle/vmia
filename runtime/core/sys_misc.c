// System calls small enough to need no subsystem of their own: uname, sysinfo, prctl and the
// process's name, sched_getaffinity, sched_getparam, getcpu, getrandom, splice's answer, chroot,
// signalfd's arguments, and inotify's stand-in (sys_misc.h).
#include "sys_misc.h"
#include "abi/darwin/sandbox.h"
#include "core/task/seccomp.h"
#include "core/task/clock.h"
#include "linux_errno.h"
#include "fs/kernfs.h"
#include "net/identity.h"
#include "core/instance/process_table.h"
#include "core/task/signalfd.h"
#include "core/task/sys_cred.h"
#include "core/fd/sys_file.h"
#include "core/task/sys_process.h"
#include "core/task/sys_task.h"
#include "core/host_sync.h"
#include "core/fs/cgroup.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

int64_t getrandom_guest(KernelTask *task, const uint64_t args[6]) {
    enum { GRND_NONBLOCK = 1, GRND_RANDOM = 2, GRND_INSECURE = 4, CHUNK = 16384 };
    const GuestMemory *memory = task->process->memory;
    uint64_t flags = args[2];
    if (flags & ~(uint64_t)(GRND_NONBLOCK | GRND_RANDOM | GRND_INSECURE)) return -LINUX_EINVAL;
    if ((flags & (GRND_RANDOM | GRND_INSECURE)) == (GRND_RANDOM | GRND_INSECURE)) return -LINUX_EINVAL;
    // The host's generator is seeded once the host runs, so neither GRND_RANDOM nor GRND_NONBLOCK
    // changes what it gives. Linux's MAX_RW_COUNT: INT_MAX rounded down to a page.
    uint64_t limit = INT32_MAX & ~(uint64_t)(memory->page_size - 1);
    uint64_t count = args[1] < limit ? args[1] : limit;
    uint64_t done = 0;
    unsigned char bytes[CHUNK];
    while (done < count) {
        // A long fill ends early for a signal, with what it gave so far, as Linux's does.
        if (done && kernel_signal_deliverable(task)) break;
        size_t part = count - done < CHUNK ? (size_t)(count - done) : CHUNK;
        int error = host_random_bytes(bytes, part);
        if (error) return done ? (int64_t)done : error;
        size_t copied = guest_copy_out_prefix(memory, (GuestAddress){args[0] + done}, bytes, part);
        done += copied;
        if (copied < part) break; // memory the guest cannot write
    }
    memset(bytes, 0, sizeof(bytes));
    return done || !count ? (int64_t)done : -LINUX_EFAULT;
}

int64_t personality_guest(KernelTask *task, uint64_t persona) {
    KernelProcessTable *table = kernel_cred_table(task->process);
    if (!table) return (uint32_t)persona == UINT32_MAX ? 0 : -LINUX_ENOSYS;
    return kernel_ptable_personality(table, task->process->pid, (uint32_t)persona);
}

int64_t uname_guest(KernelTask *task, GuestAddress address, const char *machine) {
    const GuestMemory *memory = task->process->memory;
    LinuxUtsname fields = {
        .sysname = "Linux",
        .release = "6.6.0",
        .version = "#1",
    };
    // The node and domain names are the guest's network identity's (core/net/identity.h).
    char hostname[KERNEL_HOSTNAME_BYTES] = {0};
    KernelProcessTable *table = kernel_cred_table(task->process);
    if (table && kernel_ptable_darwin_sandbox_sysctl(table, task->process->pid, "kern.hostname", 0))
        return -LINUX_EPERM;
    kernel_ptable_hostname(table, hostname, 0);
    const char *name = hostname[0] ? hostname : kernel_net_identity.hostname;
    snprintf(fields.nodename, sizeof(fields.nodename), "%.*s", (int)sizeof(fields.nodename) - 1, name);
    snprintf(fields.domainname, sizeof(fields.domainname), "%s", kernel_net_identity.domainname);
    // Linux's override_architecture: PER_LINUX32 shows the 32-bit machine (COMPAT_UTS_MACHINE).
    enum { PER_MASK = 0xff, PER_LINUX32 = 0x0008 };
    int64_t persona = table ? kernel_ptable_personality(table, task->process->pid, UINT32_MAX) : 0;
    if (persona >= 0 && (persona & PER_MASK) == PER_LINUX32)
        machine = !strcmp(machine, "aarch64") ? "armv8l" : !strcmp(machine, "x86_64") ? "i686" : machine;
    memcpy(fields.machine, machine, strlen(machine) + 1);
    if (guest_memory_prefix(memory, address, sizeof(fields), GUEST_WRITE) != sizeof(fields))
        return -LINUX_EFAULT;
    guest_memory_write(memory, address.value, &fields, sizeof(fields));
    return 0;
}

typedef struct {
    int64_t uptime;
    uint64_t loads[3];
    uint64_t totalram;
    uint64_t freeram;
    uint64_t sharedram;
    uint64_t bufferram;
    uint64_t totalswap;
    uint64_t freeswap;
    uint16_t procs;
    uint16_t pad;
    uint32_t pad2;
    uint64_t totalhigh;
    uint64_t freehigh;
    uint32_t mem_unit;
    uint32_t pad3;
} LinuxSysinfo64;

int64_t sysinfo_guest(const GuestMemory *memory, uint64_t address) {
    LinuxSysinfo64 info = {0};
    int64_t now = kernel_clock_boottime_ns();
    info.uptime = now / 1000000000 + !!(now % 1000000000);
    KernelProcessTable *table = kernel_current ? kernel_process_table(kernel_current->process) : NULL;
    uint64_t resident;
    unsigned count = kernel_ptable_usage(table, &resident);
    info.procs = count > UINT16_MAX ? UINT16_MAX : (uint16_t)count;
    info.totalram = (uint64_t)KERNEL_RAM_KB / 4;
    info.freeram = kernel_free_kb(resident) / 4;
    info.mem_unit = 4096;
    if (guest_memory_prefix(memory, (GuestAddress){address}, sizeof(info), GUEST_WRITE) != sizeof(info))
        return -LINUX_EFAULT;
    guest_memory_write(memory, address, &info, sizeof(info));
    return 0;
}

int64_t prctl_guest(const uint64_t args[6]) {
    int opt = (int)(uint32_t)args[0];
    switch (opt) {
    case 1: // PR_SET_PDEATHSIG
    case 4: // PR_SET_DUMPABLE
    case 29: // PR_SET_TIMERSLACK
    case 0x53564d41: // PR_SET_VMA (PartitionAlloc)
        return 0;
    case 3: // PR_GET_DUMPABLE
        return 1;
    case 30: // PR_GET_TIMERSLACK
        return 50000;
    default:
        return -LINUX_EINVAL;
    }
}

// PR_SET_NAME and PR_GET_NAME: the calling thread's name (KernelTask.comm), as on Linux. A new
// name is up to 16 bytes of guest memory, cut at its NUL or the 16th byte.
static int64_t thread_name(KernelTask *task, int setting, uint64_t address) {
    const GuestMemory *memory = task->process->memory;
    if (!setting) {
        if (guest_memory_prefix(memory, (GuestAddress){address}, sizeof(task->comm), GUEST_WRITE) != sizeof(task->comm))
            return -LINUX_EFAULT;
        guest_memory_write(memory, address, task->comm, sizeof(task->comm));
        return 0;
    }
    int32_t pid = task->process->pid;
    int error = kernel_ptable_darwin_proc_access(kernel_cred_table(task->process), pid, pid,
                                                DARWIN_SANDBOX_PROCESS_SETCONTROL);
    if (error) return error;
    char name[sizeof(task->comm)] = {0};
    size_t readable = guest_memory_prefix(memory, (GuestAddress){address}, sizeof(name) - 1, GUEST_READ);
    if (!readable) return -LINUX_EFAULT;
    guest_memory_read(memory, address, name, readable);
    if (readable < sizeof(name) - 1 && !memchr(name, 0, readable)) return -LINUX_EFAULT; // runs off the mapping
    kernel_task_set_comm(task, name);
    return 0;
}

// prctl: the credential options are core/task/sys_cred.h's, the subreaper the process table's, the rest
// prctl_guest's.
int64_t prctl_task(KernelTask *task, const uint64_t args[6]) {
    enum { PR_GET_DUMPABLE = 3, PR_SET_DUMPABLE = 4, PR_SET_NAME = 15, PR_GET_NAME = 16, PR_SET_CHILD_SUBREAPER = 36,
           PR_GET_CHILD_SUBREAPER = 37 };
    int option = (int)(uint32_t)args[0];
    if (option == 21) return kernel_seccomp_mode(task); // PR_GET_SECCOMP
    if (option == 22) { // PR_SET_SECCOMP
        if (args[1] != 2) return -LINUX_EINVAL; // SECCOMP_MODE_FILTER
        return kernel_seccomp(task, 1, 0, args[2]);
    }
    int64_t credentials = kernel_sys_prctl_cred(task, args);
    if (credentials != -LINUX_ENOSYS) return credentials;
    KernelProcessTable *table = kernel_process_table(task->process);
    // Whether the process dumps core (KernelPidRecord.dumpable): the guest sets 0 or 1 only.
    const HostProc *host = task->process->host ? task->process->host->proc : NULL;
    if (!table && host && host->dumpable && (option == PR_GET_DUMPABLE || option == PR_SET_DUMPABLE)) {
        if (option == PR_SET_DUMPABLE && args[1] > 1) return -LINUX_EINVAL;
        return host->dumpable(task, option == PR_GET_DUMPABLE ? -1 : (int)args[1]);
    }
    if (option == PR_GET_DUMPABLE && table) return kernel_ptable_dumpable(table, task->process->pid, -1);
    if (option == PR_SET_DUMPABLE && table) {
        if (args[1] > 1) return -LINUX_EINVAL;
        int dumpable = kernel_ptable_dumpable(table, task->process->pid, (int)args[1]);
        return dumpable < 0 ? dumpable : 0;
    }
    if ((option == PR_SET_CHILD_SUBREAPER || option == PR_GET_CHILD_SUBREAPER) && kernel_process_table(task->process))
        return kernel_child_subreaper(task, option == PR_SET_CHILD_SUBREAPER, args[1]);
    if (option == PR_SET_NAME || option == PR_GET_NAME) return thread_name(task, option == PR_SET_NAME, args[1]);
    return prctl_guest(args);
}

// sched_getaffinity (pid, len, mask) and sched_setaffinity (pid, len, mask), with CPU masks of one
// 64-bit word, as a kernel with 64 CPU ids. A thread runs on the CPUs it asked for within those of
// its cpuset (core/fs/cgroup.h, kernel_cgroup_cpus_allowed), or on all of its cpuset's when the two
// do not meet: what sched_getaffinity shows, of the CPUs online. sched_setaffinity keeps the mask as
// asked (KernelPidRecord.affinity), and refuses one that meets none of the cpuset's online CPUs
// (EINVAL). The host's own threads are not bound to the mask.
static int64_t sched_affinity(KernelTask *task, int set, const uint64_t args[6]) {
    const GuestMemory *memory = task->process->memory;
    size_t len = (size_t)args[1];
    uint64_t asked = 0;
    if (set) { // get_user_cpu_mask: what fits of the caller's bytes, the rest none
        size_t n = len < sizeof(asked) ? len : sizeof(asked);
        if (n && guest_memory_prefix(memory, (GuestAddress){args[2]}, n, GUEST_READ) != n) return -LINUX_EFAULT;
        if (n) guest_memory_read(memory, args[2], &asked, n);
    } else if (len < sizeof(uint64_t) || len % sizeof(uint64_t)) {
        return -LINUX_EINVAL;
    }
    int cpus = kernel_online_cpus();
    uint64_t online = cpus >= 64 ? UINT64_MAX : (UINT64_C(1) << cpus) - 1, mask = 0;
    KernelProcessTable *table = kernel_process_table(task->process);
    int32_t pid = (int32_t)args[0], tid = task->tid;
    uint64_t allowed = online;
    if (pid < 0) return -LINUX_ESRCH;
    if (table) {
        int error = kernel_ptable_affinity(table, task->tid, set ? kernel_task_cred(task) : NULL, pid, &tid, &mask);
        if (error) return error;
        allowed = kernel_cgroup_cpus_allowed(task->process->instance, tid) & online;
    }
    if (set) {
        if (!(asked & allowed)) return -LINUX_EINVAL;
        if (table) kernel_ptable_set_affinity(table, tid, asked);
        return 0;
    }
    uint64_t effective = mask & allowed ? mask & allowed : allowed;
    if (guest_memory_prefix(memory, (GuestAddress){args[2]}, sizeof(effective), GUEST_WRITE) != sizeof(effective))
        return -LINUX_EFAULT;
    guest_memory_write(memory, args[2], &effective, sizeof(effective));
    return (int64_t)sizeof(effective);
}

int64_t sched_getaffinity_guest(KernelTask *task, const uint64_t args[6]) { return sched_affinity(task, 0, args); }
int64_t sched_setaffinity_guest(KernelTask *task, const uint64_t args[6]) { return sched_affinity(task, 1, args); }

// sched_getparam (pid, param): priority 0, SCHED_OTHER's.
int64_t sched_getparam_guest(const GuestMemory *memory, uint64_t address) {
    int32_t zero = 0;
    if (guest_memory_prefix(memory, (GuestAddress){address}, sizeof(zero), GUEST_WRITE) != sizeof(zero))
        return -LINUX_EFAULT;
    guest_memory_write(memory, address, &zero, sizeof(zero));
    return 0;
}

// getcpu (cpu, node, cache): CPU 0 of node 0. The guest's threads are not tied to a CPU it could
// name, and callers (the JVM, allocators with per-CPU caches) want any valid id.
int64_t getcpu_guest(const GuestMemory *memory, const uint64_t args[6]) {
    uint32_t zero = 0;
    for (int i = 0; i < 2; ++i) {
        if (!args[i]) continue;
        if (guest_memory_prefix(memory, (GuestAddress){args[i]}, sizeof(zero), GUEST_WRITE) != sizeof(zero))
            return -LINUX_EFAULT;
        guest_memory_write(memory, args[i], &zero, sizeof(zero));
    }
    return 0;
}

// splice and tee: Linux's answer for descriptors it cannot splice (EINVAL), for every pair, after
// EBADF. Callers then copy by read and write: Go's io.Copy between sockets tries splice first and
// takes any error but EINVAL as the copy's own (ENOSYS broke every TCP proxy written in Go).
int64_t splice_guest(KernelTask *task, uint64_t fd_in, uint64_t fd_out) {
    GuestFdTable *files = kernel_task_files(task)->table;
    if (!guest_fd_get(files, (int)(uint32_t)fd_in) || !guest_fd_get(files, (int)(uint32_t)fd_out))
        return -LINUX_EBADF;
    return -LINUX_EINVAL;
}

int64_t signalfd_guest(KernelTask *task, const uint64_t args[6], int has_flags) {
    const GuestMemory *memory = task->process->memory;
    if (args[2] != sizeof(uint64_t)) return -LINUX_EINVAL;
    uint64_t mask;
    if (guest_copy_in(memory, args[1], &mask, sizeof(mask))) return -LINUX_EFAULT;
    return kernel_signalfd(kernel_task_files(task)->table, task->process, (int)(int32_t)args[0], mask,
                           has_flags ? (unsigned)args[3] : 0);
}

int64_t inotify_init_guest(KernelTask *task, uint32_t flags) {
    if (flags & ~(uint32_t)(GUEST_EVENT_NONBLOCK | GUEST_EVENT_CLOEXEC)) return -LINUX_EINVAL;
    const GuestFdEventOps *events = task->process->host ? task->process->host->events : NULL;
    if (!events || !events->counter) return -LINUX_ENOSYS;
    // Reuse a zero-count eventfd: pollable/epollable, read returns EAGAIN when nonblocking,
    // and cleanly satisfies Chromium's FilePathWatcher / DnsConfigServicePosix watch setup.
    return events->counter(kernel_task_files(task)->table, 0, flags);
}

int64_t inotify_add_watch_guest(KernelTask *task, int fd) {
    static _Atomic int next_wd = 1;
    if (!guest_fd_get(kernel_task_files(task)->table, fd)) return -LINUX_EBADF;
    int wd = atomic_fetch_add_explicit(&next_wd, 1, memory_order_relaxed);
    if (wd <= 0) wd = 1;
    return wd;
}

int64_t inotify_rm_watch_guest(KernelTask *task, int fd) {
    if (!guest_fd_get(kernel_task_files(task)->table, fd)) return -LINUX_EBADF;
    return 0;
}

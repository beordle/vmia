// A Linux x86-64 guest process on a Linux x86-64 host, run by one of the engines of
// linux/engine.h.
//
//   elfrun-linux PROGRAM [ARG...]
//   elfrun-linux --restore SNAPSHOT
//
// ELFRUN_CONTROL names a FIFO on which the worker takes commands, such as "snapshot FILE"; a
// snapshot continues in another worker with --restore (see "Snapshots" below).
//
// ELFRUN_INSN_POLICY sets what the engine does with host-revealing instructions
// (x86_insn_policy_parse), for example ELFRUN_INSN_POLICY=cpuid=emulate,rdtsc=emulate,rdrand=forbid;
// ELFRUN_CPU names the CPU baseline the guest is shown, for example ELFRUN_CPU=x86-64-v2. The
// engine reads both (x86_shadow_configure; configure_engine) as the Windows x64 worker reads
// --insn-policy and --cpu. ELFRUN_ENGINE may only name the one engine, shadow; aot and aot-wait,
// the retired AOT engine's, run it too, with a warning.
//
// ELFRUN_EGRESS is where the guest's network traffic goes (core/net/egress.h): direct (the
// default), deny, or socks5://[USER[:PASSWORD]@]HOST:PORT. The guest's loopback is the instance's
// own (core/net/loopback.h); ELFRUN_PUBLISH lists the ports the host reaches it at, as docker -p
// takes them: [ADDRESS:]HOST_PORT:GUEST_PORT[/tcp|/udp], separated by commas. ELFRUN_DNS is what
// becomes of the guest's DNS queries (core/net/dns.h), for example
// ELFRUN_DNS='*.ads.example nxdomain; fake-ip:198.18.0.0/15', or rules:FILE; unset, none is
// intercepted (configure_egress).
//
// ELFRUN_ROOT is the host directory that is the guest's root file system, the host's own root
// when unset. The guest cannot leave it (host/posix/dir_fs.h). /proc, /sys and /dev are the
// kernel's (core/fs/kernfs.h); /dev falls back to the host's devices, such as terminals, and
// /etc/hosts, hostname and resolv.conf are the guest's network identity (core/net/identity.h). With the host's root, the guest starts in the worker's
// working directory, otherwise at "/". A dynamically linked program starts in its interpreter
// (PT_INTERP), loaded from the guest's root.
//
// ELFRUN_ROOT_UPPER, a host directory, makes the root an overlay (core/fs/overlayfs.h): ELFRUN_ROOT
// is only read, and what the guest changes goes to ELFRUN_ROOT_UPPER, which keeps it for later
// runs. A forked child shares it, as it shares every host directory.
//
// ELFRUN_ROOT_CACHE says what path resolution may keep of the root's names (core/dcache.h):
// `trust` (the default for ELFRUN_ROOT and ELFRUN_ROOT_UPPER: the instance owns them, and nothing
// outside it changes them while it runs), `revalidate` (each name the cache knows is checked
// against the host, by device, inode and change time; the default for the host's own root and
// /dev), or `none`.
//
// The Linux host is for development and verification, not a product: there is no launcher and
// no sandbox beyond the root directory (refactor/06-hosts.md). Open files are host files
// (host/posix/host_file.h); core/ answers every file system call (core/sys_file.h).
//
// Each guest thread is a host thread, and fork is the host's fork: a child process is a copy of
// this worker. A vfork child runs in its parent's worker until it calls execve or exits
// (start_vfork). execve replaces the guest program in this worker (linux/program.h).
//
// Guest pids and tids are the instance's own, from its process table (core/process_table.h),
// which lives in memory the first worker maps shared before any fork: the first process is pid 1,
// whatever the host numbers it. The table knows each one's host pid and tid; core/ routes kill and
// tgkill through it, and the senders' host pids in signals the host delivers are translated back
// (catch_signal). Each worker reaps its own host children (the reaper thread, reap_host_children),
// so one that a host signal ends leaves a zombie in the table, not a ghost. Before the first guest
// process starts, elfrun-linux forks the instance's broker (linux/broker.h), which stays what the
// caller started: it is the host's child subreaper, so host orphans come to it and it reports
// them, and it opens one member's descriptors in another (Instance.import_handle). A worker whose
// guest has a shared mapping has a keeper (linux/host_process.h): a host process in its address
// space that walks the robust futex lists SIGKILL or a crash of the worker left, which its reaper
// waits for before it reaps (keep_shared_memory).
//
// Signals go through the host: it ignores the ones the guest ignores (route_signal), and its
// handler posts the others to the kernel (core/sys_signal.h), which carries out default actions
// as they arrive and delivers the rest when a system call ends or at a safe point. The kernel
// kicks the thread that is to take a signal (interrupt_task, LinuxEngine.kick): a host call it
// waits in fails with EINTR, and guest code it runs stops at a safe point (safe_point), so a
// thread computing in a loop takes its signals as promptly as one in a system call. The guest's
// kill and the like are the host's (send_signal). Faults of guest code are delivered at a safe
// point too (kernel_signal_fault); the engine's host handler for SIGSEGV, SIGBUS, SIGILL, SIGFPE
// and SIGTRAP hands the ones a process sent to catch_signal.
//
// execve in a process with several threads ends the others first, as Linux does: the kernel marks
// them exiting and kicks them, and each ends when it reaches the kernel (kernel_exec_end_threads):
// at a system call (exit_thread) or a safe point (end_thread).

#include "broker.h"
#include "engine.h"
#include "host_process.h"
#include "memory.h"
#include "program.h"
#include "syscall_filter.h"
#include "../abi/guest_abi.h"
#include "../abi/x86_64/context.h"
#include "../core/abi_wire.h"
#include "../core/clock.h"
#include "../core/epoll.h"
#include "../core/errno_map.h"
#include "../core/fasync.h"
#include "../core/fs/overlayfs.h"
#include "../core/futex.h"
#include "../core/guest.h"
#include "../core/host.h"
#include "../core/instance.h"
#include "../core/mm.h"
#include "../core/net/dns.h"
#include "../core/net/egress.h"
#include "../core/snapshot.h"
#include "../core/socket.h"
#include "../core/sys_file.h"
#include "../core/sys_process.h"
#include "../core/sys_task.h"
#include "../core/sys_signal.h"
#include "../core/vfork.h"
#include "../core/task.h"
#include "../core/vdso.h"
#include "../core/vfs.h"
#include "../host/posix/dir_fs.h"
#include "../host/posix/host_events.h"
#include "../host/posix/host_file.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <linux/futex.h>
#include <poll.h>
#include <sched.h>
#include <semaphore.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

enum {
    STACK_BYTES = 8 << 20,
    DISPATCH_STACK_BYTES = 1 << 20, // where engine code and the kernel layer run, per thread
    HOST_THREAD_STACK_BYTES = DISPATCH_STACK_BYTES + (256 << 10),
    SIGNAL_COUNT = 64,
    ARCH_SET_FS = 0x1002,
    ARCH_GET_FS = 0x1003,
    EXIT_WORKER_FAILURE = 125,
    // Every signal a worker sends a worker (queue_guest_signal) carries the guest's own siginfo:
    // Linux's layout with the guest's pid and uid, fixed by its sender when it sends, as Linux's
    // is. The host queues a signal for another process only with a negative si_code, so it goes
    // as SI_QUEUE, and si_errno holds GUEST_SIGINFO_TAG in its upper half, the guest's code
    // (biased, for the negative ones) and whether it is for one thread. guest_record undoes it.
    // Job control's signals (SIGSTOP, SIGTSTP, SIGTTIN, SIGTTOU, SIGCONT) go as
    // LINUX_KICK_SIGNAL, which every worker catches, with the guest's signal in GUEST_SIGINFO_JOB
    // (job_signals): a host SIGSTOP would stop the receiver wherever it is, its locks held
    // (core/sys_signal.c, "Stops"), and the host delivers the standard signals lowest first, a
    // SIGCONT before the stop sent ahead of it; one real-time signal keeps them in order.
    GUEST_SIGINFO_TAG = 0x4b43,
    // The same for a signal of a vfork child, which goes to the host thread it runs on
    // (HOST_SIGNAL_VFORK, and with GUEST_SIGINFO_THREAD HOST_SIGNAL_VFORK_THREAD): the child that
    // thread runs takes it (catch_signal). Without the tag, GUEST_SIGINFO_THREAD is for the
    // thread as the host process's own.
    GUEST_SIGINFO_TAG_VFORK = 0x4b56,
    GUEST_SIGINFO_TAG_SHIFT = 16,
    GUEST_SIGINFO_CODE = 0xfff,
    GUEST_SIGINFO_BIAS = 0x800,
    GUEST_SIGINFO_THREAD = 0x1000,
    GUEST_SIGINFO_JOB_SHIFT = 13,
    GUEST_SIGINFO_JOB = 0x7 << GUEST_SIGINFO_JOB_SHIFT,
};
// The guest's window is [GUEST_BASE, MM_ARENA_END): core/mm.h's arena, where the guest's memory
// goes unless it names an address, and below it room for fixed-address programs and MAP_FIXED.
// The layout is core's, the same on every run and every host: the stack, the program and every
// mapping land at the same addresses, so a run can be reproduced, and a snapshot can be restored
// on another host. The worker itself lies above the
// window: Linux loads a PIE at two thirds of the 47-bit space (0x555555554000 and up, wherever
// ASLR puts it) with its brk heap right after it, and its libraries, thread stacks and other
// mappings higher still, top-down from below the stack.
static const uint64_t GUEST_BASE = 0x10000; // the usual vm.mmap_min_addr

// A guest thread and the host thread that runs it. `guest` is first: the engines know only it;
// the kernel knows only `task`.
typedef struct {
    LinuxGuestThread guest;
    KernelTask task;
    jmp_buf exit; // where the host thread goes when the guest thread ends (run_thread)
    // A thread of a restored snapshot: its registers, as the snapshot recorded them, until it
    // starts (LinuxEngine.restore). NULL otherwise.
    unsigned char *restored;
    size_t restored_size;
} WorkerThread;

static WorkerThread *task_thread(KernelTask *task) {
    return (WorkerThread *)((char *)task - offsetof(WorkerThread, task));
}

static struct {
    const LinuxEngine *engine;
    KernelProcess process;
    LinuxAddressSpace space;
    GuestFdTable files;
    KernelFiles kernel_files;
    KernelVfs vfs;
    KernelLocalInstance instance; // its process table is in memory every worker of the instance maps
    KernelEgressConfig egress; // where guest network traffic goes (instance.instance.egress)
    DirFs root;    // the guest's root file system; with ELFRUN_ROOT_UPPER, its lower layer
    DirFs upper;   // ELFRUN_ROOT_UPPER, the overlay's upper layer
    KernelOverlayFs overlay;
    DirFs devices; // the host's /dev, below the kernel's devices
    KernelMount host_devices;
    GuestCpuModel cpu; // what the guest is shown of its CPU (configure_engine)
    GuestCpuAux cpu_aux;
    char cpu_features[1024];
    WorkerThread main_thread;
    unsigned live_threads; // the process ends when the last one does
    int test_hooks;        // ELFRUN_TEST_HOOKS=1: the test-only operation (GUEST_TEST_HANDLE) answers
    // The host's controlling terminal as the table knows it (kernel_terminal_inherit), whose
    // signals reach only its guest foreground group (catch_signal); 0 when the guest does not have it.
    uint32_t host_terminal;
} worker;

static GuestMemory *memory(void) { return &worker.space.memory; }
static KernelProcessTable *processes(void) { return &worker.instance.processes; }

static _Noreturn void fail(const char *message) {
    fprintf(stderr, "elfrun-linux: %s\n", message);
    _exit(EXIT_WORKER_FAILURE);
}

// The process's locks are core's, in coarse mode (core/kernel_lock.h): the process lock
// (KernelLocks.big) is held while a system call runs, at a safe point and while a thread ends,
// and dropped while it blocks in the host (kernel_block_hooks, kernel_block_begin). The address
// space's lock (KernelLocks.mm) is linux/memory.h's.

// Guest sockets are host sockets (core/socket.h); those on the guest's own addresses are the
// instance's loopback network (core/net/loopback.h). AF_UNIX sockets are the instance's own, in
// its shared memory (core/net/unix_socket.h), named in the guest's mounts.
static const GuestSockets sockets = {.memory = &worker.space.memory,
                                     .files = &worker.files,
                                     .kernel_files = &worker.kernel_files,
                                     .unlock = kernel_block_begin_current,
                                     .lock = kernel_block_end_current};

// A vfork child (core/vfork.h) runs on the thread that called vfork, as a process of its own
// (KernelVforkChild: its KernelProcess, descriptor table and file state), until it calls execve or
// exits; the host process's own (worker.process, worker.files, worker.kernel_files) stay the
// parent's, whose other threads go on meanwhile.
typedef struct WorkerVfork {
    KernelVforkChild child; // first: what core/vfork.h hands back is this
    // The parent thread's own, which it gets back (finish_vfork).
    uint64_t guest_fs;
    uint32_t *clear_child_tid;
    pid_t thread; // the host thread it runs on
    struct WorkerVfork *next_running;
} WorkerVfork;

// The vfork children running on this worker's threads, changed and read under the locks of
// KSYS_LOCK_ALL (which clone, execve and the exit of a vfork child take): a host fork copies
// their descriptor tables with the rest of the worker, and the new process lets go of those
// that are not its own (become_child_process). Otherwise their references would keep the host
// files open there: another thread's O_CLOEXEC pipe, which its parent waits to see closed.
static struct WorkerVfork *running_vforks;

static WorkerVfork *vfork_child(KernelProcess *process) { return (WorkerVfork *)kernel_vfork_child(process); }

// What the calls of the process `task` runs for use: its descriptors, file state and sockets.
static const GuestHost host;
static const GuestHost *host_of(const KernelTask *task) { return kernel_vfork_host(task->process, &host); }
static GuestFdTable *files_of(const KernelTask *task) { return host_of(task)->files; }
static KernelFiles *kernel_files_of(const KernelTask *task) { return host_of(task)->kernel_files; }
static const GuestSockets *sockets_of(const KernelTask *task) { return kernel_vfork_sockets(task->process, &sockets); }

static int64_t host_result(int64_t result) { return result < 0 ? -(int64_t)errno : result; }

static int writable(uint64_t address, size_t size) {
    return guest_memory_prefix(memory(), (GuestAddress){address}, size, GUEST_WRITE) == size;
}

// getrusage: the host's numbers for this worker, which is the guest process (its translation
// included), its reaped children, which are its guest children's workers, or the calling thread.
// The host is x86-64 Linux, so its struct rusage is the guest's.
static int64_t resource_usage(int32_t who, uint64_t output) {
    if (who != RUSAGE_SELF && who != RUSAGE_CHILDREN && who != RUSAGE_THREAD) return -LINUX_EINVAL;
    struct rusage usage;
    if (getrusage(who, &usage)) return -errno;
    if (!writable(output, sizeof(usage))) return -LINUX_EFAULT;
    memcpy(guest_memory_data(memory(), output), &usage, sizeof(usage));
    return 0;
}

static int64_t make_pipe(GuestFdTable *table, uint64_t output, uint64_t flags) {
    if (flags & ~(uint64_t)(KOPEN_NONBLOCK | KOPEN_CLOEXEC)) return -LINUX_EINVAL;
    if (!writable(output, 2 * sizeof(int32_t))) return -LINUX_EFAULT;
    int host[2];
    if (pipe2(host, O_CLOEXEC | (flags & KOPEN_NONBLOCK ? O_NONBLOCK : 0))) return -errno;
    unsigned fd_flags = flags & KOPEN_CLOEXEC ? GUEST_FD_CLOEXEC : 0;
    GuestFdResource ends[2];
    int error = host_file_open(host[0], NULL, &kernel_block_hooks, &ends[0]);
    if (error) {
        close(host[1]);
        return error;
    }
    if ((error = host_file_open(host[1], NULL, &kernel_block_hooks, &ends[1]))) {
        guest_resource_close(ends[0]);
        return error;
    }
    int32_t guest[2];
    guest[0] = guest_fd_add(table, ends[0], fd_flags);
    if (guest[0] < 0) {
        guest_resource_close(ends[1]);
        return guest[0];
    }
    guest[1] = guest_fd_add(table, ends[1], fd_flags);
    if (guest[1] < 0) {
        guest_fd_close(table, guest[0]);
        return guest[1];
    }
    memcpy((void *)(uintptr_t)output, guest, sizeof(guest));
    return 0;
}

// The keeper (linux/host_process.h) of a process that has a shared mapping, before the guest can
// put a robust futex there.
static void keep_shared_memory(void) {
    if (linux_memory_shared(&worker.space)) linux_keeper_start(&worker.process);
}

static int64_t map_file(GuestFdTable *table, const uint64_t args[6]) {
    const GuestFdResource *file = guest_fd_get(table, (int)(uint32_t)args[4]);
    if (!file) return -LINUX_EBADF;
    // The host file holds the pages (a FUSE passthrough open's is its backing file).
    MmSource source = {.host_file = host_file_fd(guest_resource_host_file(file))};
    // A file whose bytes are a memory object (a tmpfs file) maps the object: a memfd.
    if (source.host_file < 0 && file->ops && file->ops->memory_object) {
        int64_t handle;
        uint64_t end = args[5] > UINT64_MAX - args[1] ? UINT64_MAX : args[5] + args[1];
        uint64_t capacity;
        int error = file->ops->memory_object(file->metadata, end, &handle, &capacity, &source.object);
        if (error) return error;
        source.host_file = handle;
    }
    if (source.host_file < 0) return -LINUX_ENODEV;
    return linux_memory_map(&worker.space, args, &source);
}

static int64_t map(GuestFdTable *table, const uint64_t args[6]) {
    int64_t result = args[3] & MAP_ANONYMOUS ? linux_memory_map(&worker.space, args, NULL) : map_file(table, args);
    if (result >= 0 && (args[3] & MAP_TYPE) != MAP_PRIVATE) keep_shared_memory();
    return result;
}

static int64_t arch_control(LinuxGuestThread *thread, uint64_t code, uint64_t argument) {
    switch (code) {
    case ARCH_SET_FS:
        if (argument >= worker.space.high) return -LINUX_EPERM;
        thread->guest_fs = argument; // the engine gives it to guest code on return
        return 0;
    case ARCH_GET_FS:
        if (!writable(argument, sizeof(uint64_t))) return -LINUX_EFAULT;
        memcpy((void *)(uintptr_t)argument, &thread->guest_fs, sizeof(uint64_t));
        return 0;
    default:
        // ARCH_SET_GS and the rest: the engine keeps its thread block in the GS base.
        return -LINUX_EINVAL;
    }
}

// Whether the host kernel keeps its clocks on the TSC: it found the TSC synchronized between CPUs
// and steady, so the vDSO's clocks may read it too (x86_shadow_vdso_counter).
static int host_keeps_time_on_tsc(void) {
    char source[16] = {0};
    int fd = open("/sys/devices/system/clocksource/clocksource0/current_clocksource", O_RDONLY | O_CLOEXEC);
    ssize_t count = fd < 0 ? -1 : read(fd, source, sizeof(source) - 1);
    if (fd >= 0) close(fd);
    return count >= 3 && !strcmp(source, "tsc\n");
}

static int sample_clock(uint32_t clock, int resolution, int64_t value[2]) {
    struct timespec time;
    if ((resolution ? clock_getres : clock_gettime)((clockid_t)clock, &time)) return -errno;
    value[0] = time.tv_sec;
    value[1] = time.tv_nsec;
    return 0;
}

static WorkerThread *worker_thread(LinuxGuestThread *thread) { return (WorkerThread *)thread; }

// Calls that wait in the host kernel on guest memory: the host reads and writes the guest's
// pointers itself and reports EFAULT for a bad one, as Linux would. A signal the guest catches
// interrupts them (EINTR); one that is already deliverable keeps them from starting, and so does
// one whose kick arrives before the host call sleeps (linux_thread_host_call).
static int64_t blocking_syscall(KernelTask *task, long number, const uint64_t args[6]) {
    if (kernel_signal_deliverable(task)) return -LINUX_EINTR;
    kernel_block_begin(task);
    long result = linux_thread_host_call(&task_thread(task)->guest, number, args);
    kernel_block_end(task);
    return result;
}

// The same for a call whose args[slot] points to an absolute time of `clock`: the host waits for
// the time its own clock tells, which a restored guest's monotonic clocks are ahead of or behind
// (core/clock.h).
static int64_t blocking_until(KernelTask *task, long number, const uint64_t args[6], int slot, uint32_t clock) {
    struct timespec at;
    if (!args[slot] || !kernel_clock_is_monotonic(clock) || !kernel_clock_offset_ns())
        return blocking_syscall(task, number, args);
    if (guest_copy_in(memory(), args[slot], &at, sizeof(at))) return -LINUX_EFAULT;
    if (at.tv_nsec < 0 || at.tv_nsec >= 1000000000) return -LINUX_EINVAL;
    int64_t host = kernel_clock_to_host(clock, (int64_t)at.tv_sec * 1000000000 + at.tv_nsec);
    if (host < 0) host = 0;
    at = (struct timespec){.tv_sec = host / 1000000000, .tv_nsec = host % 1000000000};
    uint64_t host_args[6];
    memcpy(host_args, args, sizeof(host_args));
    host_args[slot] = (uint64_t)(uintptr_t)&at;
    return blocking_syscall(task, number, host_args);
}

// futex: the waits whose timeout is an absolute time of CLOCK_MONOTONIC.
static int64_t futex(KernelTask *task, const uint64_t args[6]) {
    enum { WAIT_BITSET = 9, WAIT_REQUEUE_PI = 11, LOCK_PI2 = 13, COMMAND = 127, CLOCK_REALTIME_FLAG = 256 };
    unsigned command = (unsigned)args[1] & COMMAND;
    int absolute = command == WAIT_BITSET || command == WAIT_REQUEUE_PI || command == LOCK_PI2;
    if (!absolute || (args[1] & CLOCK_REALTIME_FLAG)) return blocking_syscall(task, SYS_futex, args);
    return blocking_until(task, SYS_futex, args, 3, KERNEL_CLOCK_MONOTONIC);
}

// The words of PI futexes and robust lists (core/futex.h, KernelFutexWords) are host futexes:
// core/ reads and writes them as guest tids, and its waiters sleep in the host kernel on the
// shared key, which every process that maps the word reaches (a process-shared mutex). A wait
// ends for a signal or a kick as any blocking call does.
static int host_word_wait(KernelFutexWords *words, KernelTask *task, const GuestMemory *memory, uint64_t address,
                          uint32_t expected, const KernelTimespec *deadline, int realtime) {
    (void)words;
    (void)memory;
    struct timespec at;
    if (deadline) {
        int64_t ns = deadline->sec * 1000000000 + deadline->nsec;
        if (!realtime && (ns = kernel_clock_to_host(KERNEL_CLOCK_MONOTONIC, ns)) < 0) ns = 0;
        at = (struct timespec){.tv_sec = ns / 1000000000, .tv_nsec = ns % 1000000000};
    }
    const uint64_t args[6] = {address, FUTEX_WAIT_BITSET | (realtime ? FUTEX_CLOCK_REALTIME : 0), expected,
                              deadline ? (uint64_t)(uintptr_t)&at : 0, 0, FUTEX_BITSET_MATCH_ANY};
    int64_t result = blocking_syscall(task, SYS_futex, args);
    return result == -LINUX_ETIMEDOUT || result == -LINUX_EINTR ? (int)result : 0;
}

// Wakes waiters on either key: libc waits on a robust mutex with the shared one (glibc) or, for
// one that is not process-shared, the private one (musl). A plain system call: the robust lists
// of a process that a signal ends are walked in its signal handler.
static int host_word_wake(KernelFutexWords *words, uint64_t address, int count) {
    (void)words;
    long shared = syscall(SYS_futex, (uint32_t *)(uintptr_t)address, FUTEX_WAKE, count, NULL, NULL, 0);
    long private = syscall(SYS_futex, (uint32_t *)(uintptr_t)address, FUTEX_WAKE_PRIVATE, count, NULL, NULL, 0);
    return (int)((shared > 0 ? shared : 0) + (private > 0 ? private : 0));
}

static KernelFutexWords host_words = {.wait = host_word_wait, .wake = host_word_wake, .interruptible = 1};

static int64_t sleep_until(KernelTask *task, const uint64_t args[6]) {
    if (!(args[1] & TIMER_ABSTIME)) return blocking_syscall(task, SYS_clock_nanosleep, args);
    return blocking_until(task, SYS_clock_nanosleep, args, 2, (uint32_t)args[0]);
}

// ---- Signals (core/host.h) ----------------------------------------------------------------------

// The engine's own: faults in guest code, which it handles (linux/shadow.c).
static int engine_signal(int signal) {
    return signal == SIGSEGV || signal == SIGBUS || signal == SIGILL || signal == SIGFPE || signal == SIGTRAP;
}

// Whether a siginfo of the host names its sender's pid: kill's, tkill's, sigqueue's and a child's.
static int names_sender(int signal, int code) {
    return code == SI_USER || code == SI_TKILL || code == SI_QUEUE || (signal == SIGCHLD && code > 0);
}

// What a terminal sends its foreground group: the host's line discipline sends it to the host's,
// which holds every worker of the instance (core/sys_process.h, "Terminals").
static int terminal_signal(int signal) {
    return signal == SIGINT || signal == SIGQUIT || signal == SIGTSTP || signal == SIGWINCH;
}

// The signals that go as LINUX_KICK_SIGNAL, by their GUEST_SIGINFO_JOB value (0: none).
static const int job_signals[] = {0, SIGSTOP, SIGTSTP, SIGTTIN, SIGTTOU, SIGCONT};

static uint32_t job_signal_index(int signal) {
    for (uint32_t index = 1; index < sizeof(job_signals) / sizeof(job_signals[0]); ++index)
        if (job_signals[index] == signal) return index;
    return 0;
}

// Who a host signal is for: the host process's own (worker.process) or its receiving thread as one
// of its threads; the process the receiving thread runs (one that thread caused itself); or the
// vfork child that thread runs (core/vfork.h), or its one thread.
typedef enum { FOR_PROCESS, FOR_THREAD, FOR_RUNNING, FOR_VFORK, FOR_VFORK_THREAD } SignalFor;

// The guest's siginfo of host signal `signal` with `info`, and who it is for.
static LinuxSignalfdSiginfo guest_record(int signal, const siginfo_t *info, SignalFor *to) {
    LinuxSigInfo raw; // the host's siginfo_t is Linux's
    memcpy(&raw, info, sizeof(raw));
    LinuxSignalfdSiginfo record;
    uint32_t word = (uint32_t)raw.error, tag = word >> GUEST_SIGINFO_TAG_SHIFT;
    if (raw.code == SI_QUEUE && (tag == GUEST_SIGINFO_TAG || tag == GUEST_SIGINFO_TAG_VFORK)) {
        // A worker's (queue_guest_signal): the guest's siginfo as its sender gave it.
        raw.code = (int32_t)(word & GUEST_SIGINFO_CODE) - GUEST_SIGINFO_BIAS;
        raw.error = 0;
        kernel_siginfo_decode(&raw, &record);
        uint32_t job = (word & GUEST_SIGINFO_JOB) >> GUEST_SIGINFO_JOB_SHIFT;
        if (job && job < sizeof(job_signals) / sizeof(job_signals[0])) record.ssi_signo = (uint32_t)job_signals[job];
        int thread = (word & GUEST_SIGINFO_THREAD) != 0;
        *to = tag == GUEST_SIGINFO_TAG_VFORK ? (thread ? FOR_VFORK_THREAD : FOR_VFORK) : thread ? FOR_THREAD : FOR_PROCESS;
        return record;
    }
    // The host kernel's, or a process's outside the instance: Linux's siginfo, but for the
    // sender's pid, a host pid, which is the guest's (0 for a process outside the instance). One
    // the host sent this very host process as kill does is what a thread caused (SIGPIPE, SIGXFSZ),
    // for the process it runs.
    kernel_siginfo_decode(&raw, &record);
    if (names_sender(signal, info->si_code))
        record.ssi_pid = (uint32_t)kernel_ptable_pid_of_host(processes(), info->si_pid);
    *to = info->si_code == SI_TKILL ? FOR_THREAD
          : info->si_code == SI_USER && info->si_pid == getpid() ? FOR_RUNNING : FOR_PROCESS;
    return record;
}

static void interrupt_task(KernelTask *task);
static long queue_guest_signal(HostSignalTarget kind, pid_t target, pid_t group, const LinuxSignalfdSiginfo *info);

// The host's handler for the signals the guest catches: posts them to the kernel, to the thread
// it was sent to (tkill, tgkill) or the process. Also the handler of kicks, which share the
// guest's signal 64 (LINUX_KICK_SIGNAL): it sends the kicked thread on toward its safe point.
static void catch_signal(int signal, siginfo_t *info, void *context) {
    int saved_errno = errno;
    LinuxGuestThread *thread = linux_thread_current();
    if (signal == LINUX_KICK_SIGNAL && linux_thread_is_kick(thread, info)) {
        if (thread) {
            linux_thread_steer_host_call(context);
            worker.engine->interrupted(thread, context);
        }
        errno = saved_errno;
        return;
    }
    KernelTask *task = thread ? &worker_thread(thread)->task : NULL;
    SignalFor to;
    LinuxSignalfdSiginfo record = guest_record(signal, info, &to);
    // The host's terminal signals its whole foreground group; the guest's foreground group alone
    // takes it: this process, and each vfork child that runs on one of its threads, whose thread
    // is sent it as the child's.
    if (info->si_code == SI_KERNEL && terminal_signal(signal)) {
        int64_t children[8];
        int count = kernel_ptable_foreground_vfork(processes(), getpid(), worker.host_terminal, children, 8);
        for (int index = 0; index < count; ++index)
            queue_guest_signal(HOST_SIGNAL_VFORK, (pid_t)children[index], getpid(), &record);
        if (!kernel_terminal_signal_reaches(&worker.process, worker.host_terminal)) {
            errno = saved_errno;
            return;
        }
    }
    KernelProcess *running = task ? task->process : &worker.process;
    switch (to) {
    case FOR_PROCESS:
        // At the thread a vfork child runs on (core/vfork.h): the parent's, whose other threads
        // take it. This thread passes it on as it next delivers.
        kernel_signal_post(&worker.process, running == &worker.process ? task : NULL, HOST_SIGNAL_PROCESS, &record);
        if (running != &worker.process) interrupt_task(task);
        break;
    case FOR_THREAD: // for the thread as this process's, which keeps it while it runs a vfork child
        kernel_signal_post(&worker.process, task, HOST_SIGNAL_THREAD, &record);
        break;
    case FOR_RUNNING: kernel_signal_post(running, task, HOST_SIGNAL_PROCESS, &record); break;
    case FOR_VFORK:
    case FOR_VFORK_THREAD:
        // For the vfork child this thread runs; gone with the child once the thread is back.
        if (running != &worker.process)
            kernel_signal_post(running, task, to == FOR_VFORK ? HOST_SIGNAL_PROCESS : HOST_SIGNAL_THREAD, &record);
        break;
    }
    errno = saved_errno;
}

// The kernel's struct sigaction and rt_sigaction itself, without the C library, which keeps a few
// real-time signals for itself (glibc: 32 and 33) and refuses them. The guest's C library uses
// them (pthread_cancel); the worker uses none of them.
typedef struct {
    void *handler;
    unsigned long flags;
    void (*restorer)(void);
    uint64_t mask;
} HostSigaction;

enum { HOST_SA_RESTORER = 0x04000000 };

// Where a host signal handler returns to: rt_sigreturn.
void worker_sigreturn(void) __attribute__((visibility("hidden")));
__asm__(".pushsection .text\n"
        ".type worker_sigreturn, @function\n"
        "worker_sigreturn:\n"
        "    mov $15, %eax\n"
        "    syscall\n"
        ".popsection");

static void host_sigaction(int signal, const HostSigaction *update, HostSigaction *previous) {
    HostSigaction action;
    if (update) {
        action = *update;
        action.flags |= HOST_SA_RESTORER;
        action.restorer = worker_sigreturn;
    }
    syscall(SYS_rt_sigaction, signal, update ? &action : NULL, previous, sizeof(uint64_t));
}

static void route_signal(int signal, HostSignalRoute route) {
    // SIGKILL and SIGSTOP have no disposition; the engine's signals stay the engine's.
    if (signal == SIGKILL || signal == SIGSTOP || engine_signal(signal)) return;
    // No SA_RESTART: a host call it interrupts returns EINTR, and the kernel decides. Kicks are
    // caught whatever the guest does with its signal 64, which the kernel then drops.
    HostSigaction action = {.handler = (void *)catch_signal, .flags = SA_SIGINFO | SA_ONSTACK, .mask = ~UINT64_C(0)};
    // Nor SIGCHLD: ignored, the host would reap the worker's children itself (reap_host_children).
    if (route == HOST_SIGNAL_IGNORE && signal != LINUX_KICK_SIGNAL && signal != SIGCHLD)
        action = (HostSigaction){.handler = SIG_IGN};
    host_sigaction(signal, &action, NULL);
}

// The host's default action, which is Linux's: the signal is raised on this thread with it. Never
// a stop: the kernel parks a stopped process itself (job_stopped). The guest's core dump is the
// kernel's to report (core/process_table.h, kernel_ptable_exit): the host dumps none of the worker.
static void default_action(int signal) {
    static const struct rlimit no_core = {0, 0};
    syscall(SYS_prlimit64, 0, RLIMIT_CORE, &no_core, NULL);
    HostSigaction action = {.handler = SIG_DFL}, previous;
    host_sigaction(signal, &action, &previous);
    uint64_t unblock = UINT64_C(1) << (signal - 1), mask;
    syscall(SYS_rt_sigprocmask, SIG_UNBLOCK, &unblock, &mask, sizeof(mask));
    syscall(SYS_tgkill, getpid(), gettid(), signal);
    syscall(SYS_rt_sigprocmask, SIG_SETMASK, &mask, NULL, sizeof(mask));
    host_sigaction(signal, &previous, NULL);
}

// Ends the process as Linux does when execve fails after the old program is gone.
static _Noreturn void die_by_signal(int signal) {
    default_action(signal);
    _exit(128 + signal);
}

static int64_t monotonic_ns(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000000000 + now.tv_nsec;
}

static int wait_signal(KernelProcess *process, uint32_t seen, int64_t *timeout_ns) {
    int64_t start = timeout_ns ? monotonic_ns() : 0;
    struct timespec timeout = {0};
    if (timeout_ns && *timeout_ns > 0)
        timeout = (struct timespec){.tv_sec = *timeout_ns / 1000000000, .tv_nsec = *timeout_ns % 1000000000};
    kernel_block_begin_current();
    long result = syscall(SYS_futex, (uint32_t *)&process->signal_events, FUTEX_WAIT_PRIVATE, seen,
                          timeout_ns ? &timeout : NULL, NULL, 0);
    int error = errno;
    kernel_block_end_current();
    if (timeout_ns) *timeout_ns -= monotonic_ns() - start;
    return result < 0 && error == ETIMEDOUT ? -LINUX_ETIMEDOUT : 0;
}

static void signal_posted(KernelProcess *process) {
    syscall(SYS_futex, (uint32_t *)&process->signal_events, FUTEX_WAKE_PRIVATE, INT_MAX, NULL, NULL, 0);
}

// Kicks a thread of the process (HostThread.interrupt). The engine is chosen before any guest
// thread is listed or a signal is posted for one.
static void interrupt_task(KernelTask *task) { worker.engine->kick(&task_thread(task)->guest); }

// HostThread.host_call: through linux_thread_host_call, which a kick ends before the call sleeps
// as well as during it. A thread that runs no guest thread (the watch thread, the control thread)
// makes the call as it is.
static long host_call(KernelTask *task, long number, const uint64_t args[6]) {
    LinuxGuestThread *thread = linux_thread_current();
    if (thread && &worker_thread(thread)->task == task) return linux_thread_host_call(thread, number, args);
    long result = syscall(number, args[0], args[1], args[2], args[3], args[4], args[5]);
    return result < 0 ? -(long)errno : result;
}

static const HostThread host_thread = {
    .wait_signal = wait_signal, .signal_posted = signal_posted, .interrupt = interrupt_task, .host_call = host_call};
// Queues the guest's signal `info` for host process `target`, or for its thread `target` of
// process `group` (GUEST_SIGINFO_TAG). Every guest signal one worker sends a worker goes this way.
static long queue_guest_signal(HostSignalTarget kind, pid_t target, pid_t group, const LinuxSignalfdSiginfo *info) {
    LinuxSigInfo queued;
    kernel_siginfo_encode(info, &queued);
    queued.code = SI_QUEUE;
    int vfork = kind == HOST_SIGNAL_VFORK || kind == HOST_SIGNAL_VFORK_THREAD;
    int thread = kind == HOST_SIGNAL_THREAD || kind == HOST_SIGNAL_VFORK_THREAD;
    uint32_t tag = vfork ? GUEST_SIGINFO_TAG_VFORK : GUEST_SIGINFO_TAG;
    queued.error = (int32_t)(tag << GUEST_SIGINFO_TAG_SHIFT | ((uint32_t)(info->ssi_code + GUEST_SIGINFO_BIAS) & GUEST_SIGINFO_CODE) |
                             (thread ? GUEST_SIGINFO_THREAD : 0));
    int signal = (int)info->ssi_signo;
    uint32_t job = job_signal_index(signal);
    if (job) {
        queued.error |= (int32_t)(job << GUEST_SIGINFO_JOB_SHIFT);
        queued.signo = signal = LINUX_KICK_SIGNAL;
    }
    if (kind == HOST_SIGNAL_PROCESS) return syscall(SYS_rt_sigqueueinfo, target, signal, &queued);
    return syscall(SYS_rt_tgsigqueueinfo, group ? group : getpid(), target, signal, &queued);
}

// The host's side of kill, tkill, tgkill, rt_sigqueueinfo and rt_tgsigqueueinfo: the guest's
// siginfo, with the sender's guest pid and uid, to the receiver's host identity; its dispositions
// route the signal (route_signal), this process's included.
static int64_t send_signal(KernelTask *sender, HostSignalTarget kind, int32_t target, int32_t group,
                           const LinuxSignalfdSiginfo *info) {
    (void)sender;
    return host_result(queue_guest_signal(kind, target, group, info));
}

// The process stopped by `signal`, or continued (0), in the kernel (core/sys_signal.c, "Stops"):
// guest pid 1's tells the broker, its host parent, which follows a stop of the terminal's (^Z) so
// that the caller's shell sees its job stop (linux/broker.c, follow_first).
static void job_stopped(int signal) {
    (void)signal;
    if (worker.process.pid == 1) kill(getppid(), SIGCHLD);
}

static const HostProc host_proc = {.route_signal = route_signal,
                                   .default_action = default_action,
                                   .send_signal = send_signal,
                                   .job_stopped = job_stopped};

// ---- Signal-driven I/O (core/fasync.h) ---------------------------------------------------------
//
// The host kernel watches the files: a file with an owner or O_ASYNC is owned in the host by the
// worker's watch thread (F_SETOWN_EX, F_OWNER_TID), which gets ASYNC_SIGNAL with the host
// descriptor and the band for each change while O_ASYNC is set (F_SETSIG), SIGIO when the host's
// queue of them overflowed, and SIGURG for out-of-band data on a socket. It blocks them all and
// takes them with sigwaitinfo, under the process's FD locks, and core sends the guest's signals.
// sigwaitinfo also takes one of those numbers sent to the process (a guest's kill, or core's own
// signal-driven I/O, which send_signal queues): the watch thread posts it to a guest thread that
// does not block it. A fork child's thread starts as one of its files is watched; the files it
// inherited stay the parent's to watch until then.

enum { ASYNC_SIGNAL = 63 };

static struct {
    pthread_mutex_t lock;
    pid_t tid; // the watch thread's host tid, 0 before it starts
    sem_t started;
} async_watch = {.lock = PTHREAD_MUTEX_INITIALIZER};

// The watch thread's task: not one of the process's threads, but it holds the FD locks as one.
static KernelTask async_task = {.process = &worker.process};

// The host descriptor of a host file or a socket; -1 for anything else.
static int async_host_fd(const GuestFdResource *resource) {
    int fd = host_file_fd(resource);
    if (fd < 0 && guest_socket_resource(*resource)) fd = (int)guest_socket_handle(*resource);
    return fd;
}

static int same_host_fd(const GuestFdResource *resource, void *context) {
    return async_host_fd(resource) == *(const int *)context;
}

// A socket the host's SIGURG was for: one whose urgent pointer arrived. The host sends SIGURG as
// it reads the pointer (tcp_check_urg), before it marks the byte as there; poll reports POLLPRI
// only once it is, and without the socket's lock, so a watch thread that looks at once could miss
// it. A peek at the out-of-band byte takes the socket's lock, so it sees the segment whole: the
// byte (1), or EAGAIN for a pointer whose byte is still to come. With SO_OOBINLINE the byte is in
// the stream, and only POLLPRI tells.
static int has_urgent_data(const GuestFdResource *resource, void *context) {
    (void)context;
    int fd = async_host_fd(resource);
    if (!guest_socket_resource(*resource) || fd < 0) return 0;
    char byte;
    if (recv(fd, &byte, 1, MSG_OOB | MSG_PEEK | MSG_DONTWAIT) == 1 || errno == EAGAIN) return 1;
    struct pollfd urgent = {.fd = fd, .events = POLLPRI};
    return poll(&urgent, 1, 0) == 1 && (urgent.revents & POLLPRI);
}

static void *async_main(void *argument) {
    (void)argument;
    sigset_t wanted;
    sigemptyset(&wanted);
    sigaddset(&wanted, ASYNC_SIGNAL);
    sigaddset(&wanted, SIGIO);
    sigaddset(&wanted, SIGURG);
    kernel_current = &async_task;
    async_watch.tid = gettid();
    sem_post(&async_watch.started);
    for (;;) {
        siginfo_t info;
        int signal = sigwaitinfo(&wanted, &info);
        if (signal < 0) continue;
        // One sent to the process, which a thread in sigwaitinfo takes as well as one sent to it:
        // the guest's, posted to a thread that does not block it, as the host would have given it.
        if (info.si_code <= 0) {
            SignalFor to;
            LinuxSignalfdSiginfo record = guest_record(signal, &info, &to);
            kernel_lock_acquire(&async_task, KSYS_LOCK_SIGNAL);
            KernelTask *receiver = worker.process.tasks;
            for (KernelTask *task = worker.process.tasks; task; task = task->next_task)
                if (!(task->signal_mask & (UINT64_C(1) << (signal - 1)))) {
                    receiver = task;
                    break;
                }
            kernel_signal_post(&worker.process, receiver, HOST_SIGNAL_PROCESS, &record);
            kernel_lock_release(&async_task);
            continue;
        }
        kernel_lock_acquire(&async_task, KSYS_LOCK_FD);
        if (signal == ASYNC_SIGNAL) {
            int fd = info.si_fd;
            kernel_fasync_ready(&async_task, &worker.files, same_host_fd, &fd, info.si_code, info.si_band);
        } else if (signal == SIGURG) {
            kernel_fasync_urgent(&async_task, &worker.files, has_urgent_data, NULL);
        } else {
            kernel_fasync_overflow(&async_task, &worker.files);
        }
        kernel_lock_release(&async_task);
    }
    return NULL;
}

// The watch thread's tid, which it starts with every signal blocked; 0 when it cannot.
static pid_t async_thread(void) {
    pthread_mutex_lock(&async_watch.lock);
    if (!async_watch.tid) {
        sigset_t all, previous;
        sigfillset(&all);
        pthread_sigmask(SIG_SETMASK, &all, &previous);
        pthread_t thread;
        pthread_attr_t attributes;
        pthread_attr_init(&attributes);
        pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
        sem_init(&async_watch.started, 0, 0);
        if (!pthread_create(&thread, &attributes, async_main, NULL))
            while (sem_wait(&async_watch.started) && errno == EINTR) {}
        pthread_attr_destroy(&attributes);
        pthread_sigmask(SIG_SETMASK, &previous, NULL);
    }
    pid_t tid = async_watch.tid;
    pthread_mutex_unlock(&async_watch.lock);
    return tid;
}

// HostAsync.watch: the watch thread owns the host file, and gets its changes while `async`.
static int watch_async(const GuestFdResource *resource, int async) {
    int fd = async_host_fd(resource);
    if (fd < 0) return -LINUX_ENOTSUP;
    pid_t tid = async_thread();
    if (!tid) return -LINUX_EAGAIN;
    struct f_owner_ex owner = {.type = F_OWNER_TID, .pid = tid};
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || fcntl(fd, F_SETOWN_EX, &owner) || fcntl(fd, F_SETSIG, ASYNC_SIGNAL)) return -errno;
    return fcntl(fd, F_SETFL, async ? flags | O_ASYNC : flags & ~O_ASYNC) ? -errno : 0;
}

static const HostAsync host_async = {.watch = watch_async};
static const Host host_system = {.thread = &host_thread, .proc = &host_proc, .async = &host_async};

// The guest starts with the host's ignored signals ignored, as a program execve starts does, and
// the host with the guest's dispositions.
static void inherit_dispositions(KernelProcess *process) {
    for (int signal = 1; signal <= SIGNAL_COUNT; ++signal) {
        HostSigaction action = {0};
        if (signal == SIGKILL || signal == SIGSTOP || engine_signal(signal)) continue;
        host_sigaction(signal, NULL, &action);
        if (action.handler == SIG_IGN) kernel_signal_action(process, signal)->handler = KERNEL_SIG_IGN;
    }
    kernel_signal_route_all(process);
}

// ---- The process table (core/process_table.h) ---------------------------------------------------

static void yield_host(void) { sched_yield(); }

// A wait sleeps on the counter in shared memory: a futex that other workers wake. A kick or a
// signal ends it as any blocking call (blocking_syscall).
static int wait_children(void *context, KernelTask *task, _Atomic uint32_t *events, uint32_t seen) {
    (void)context;
    if (!task) { // a sleep signals do not end: a kick or a host signal only returns early
        kernel_block_begin(kernel_current);
        syscall(SYS_futex, (uint32_t *)events, FUTEX_WAIT, seen, NULL, NULL, 0);
        kernel_block_end(kernel_current);
        return 0;
    }
    const uint64_t args[6] = {(uintptr_t)events, FUTEX_WAIT, seen};
    return blocking_syscall(task, SYS_futex, args) == -LINUX_EINTR ? -LINUX_EINTR : 0;
}

// Wakes the parent's waits, and sends it the notice's SIGCHLD unless the host has: the host sends
// it to a process's host parent, which is the one reporting the change when it is the guest
// parent too. Otherwise (an orphan the broker reaped, whose guest parent is pid 1 or a subreaper)
// the table's siginfo goes as it is, but for its code, which travels in si_errno: the host queues
// a signal for another process only with a negative si_code (catch_signal undoes it). Called by
// the workers and the broker alike.
static void notify_parent(void *context, const KernelPidNotice *notice) {
    (void)context;
    syscall(SYS_futex, (uint32_t *)notice->events, FUTEX_WAKE, INT_MAX, NULL, NULL, 0);
    if (!notice->signal || notice->host == getpid() || notice->host <= 0) return;
    LinuxSignalfdSiginfo info = notice->info;
    info.ssi_signo = (uint32_t)notice->signal;
    queue_guest_signal(HOST_SIGNAL_PROCESS, (pid_t)notice->host, 0, &info);
}

// This worker's host children, reaped as they end, stop or continue: what the table learns from
// the host. A guest process ends in the table when its host process is gone (and with it its
// files and locks), with the host's wait status, which is the guest's.
static struct {
    pthread_mutex_t lock; // reaping
    pthread_cond_t forked;
    int running, forked_since;
} reaper = {.lock = PTHREAD_MUTEX_INITIALIZER, .forked = PTHREAD_COND_INITIALIZER};

static uint64_t time_ns(struct timeval time) {
    return (uint64_t)time.tv_sec * 1000000000 + (uint64_t)time.tv_usec * 1000;
}

static void reap_host_children(void *context) {
    (void)context;
    pthread_mutex_lock(&reaper.lock);
    for (;;) {
        int status;
        struct rusage usage;
        pid_t pid = linux_reap_child(&worker.instance.instance, &status, &usage);
        if (pid <= 0) break;
        if (WIFSTOPPED(status) || WIFCONTINUED(status))
            kernel_ptable_stopped(processes(), kernel_ptable_pid_of_host(processes(), pid),
                                  WIFSTOPPED(status) ? WSTOPSIG(status) : 0);
        else
            kernel_instance_process_gone(&worker.instance.instance, pid, status, time_ns(usage.ru_utime),
                                         time_ns(usage.ru_stime));
    }
    pthread_mutex_unlock(&reaper.lock);
}

// Waits for a host child to change, without reaping it, then reaps under the lock that a guest's
// wait also takes (KernelProcessTableHost.collect): neither misses what the other reaped.
static void *reaper_main(void *argument) {
    (void)argument;
    for (;;) {
        siginfo_t info;
        if (!waitid(P_ALL, 0, &info, WEXITED | WSTOPPED | WCONTINUED | WNOWAIT | __WALL)) {
            reap_host_children(NULL);
            continue;
        }
        if (errno == EINTR) continue;
        // No children: until the next fork.
        pthread_mutex_lock(&reaper.lock);
        while (!reaper.forked_since) pthread_cond_wait(&reaper.forked, &reaper.lock);
        reaper.forked_since = 0;
        pthread_mutex_unlock(&reaper.lock);
    }
    return NULL;
}

// fork in the host, with the worker's own output flushed first so that it is not written twice.
// The parent tells the open files (kernel_files_after_fork); the child does once it knows its
// guest pid (become_child_process).
static pid_t fork_host(KernelFiles *files) {
    fflush(NULL);
    pid_t pid = fork();
    if (pid > 0) kernel_files_after_fork(files, 0);
    return pid;
}

// fork_host for guest process `pid`, which `task` forks: in the parent, the table learns the
// child's host pid before the reaper can see it end, and the reaper watches it, started at the
// first child; it takes no signals. The child has no reaper until it forks in turn. The child
// starts with no signals pending, as on Linux, and keeps one sent to it as soon as the parent has
// its pid: the host's signals stay blocked until the child's queues are cleared
// (kernel_signal_on_fork), so such a signal reaches the child's after that.
static pid_t fork_child(KernelTask *task, int32_t pid) {
    // The instance's holders of the files the child inherits (AF_UNIX sockets) count it first:
    // those of the process the task runs for, which is a vfork child's when one becomes a process.
    KernelFiles *files = kernel_files_of(task);
    int prepared = kernel_files_fork_prepare(files, pid, 0);
    if (prepared < 0) {
        errno = -prepared == LINUX_ENFILE ? ENFILE : ENOMEM;
        return -1;
    }
    sigset_t all, previous;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &previous);
    pthread_mutex_lock(&reaper.lock);
    pid_t host = fork_host(files);
    int error = errno;
    if (host < 0) kernel_files_fork_prepare(files, pid, 1);
    if (!host) {
        pthread_mutex_init(&reaper.lock, NULL);
        pthread_cond_init(&reaper.forked, NULL);
        reaper.running = reaper.forked_since = 0;
        kernel_signal_on_fork(task);
    } else if (host > 0) {
        kernel_ptable_set_host(processes(), pid, host, 0);
        reaper.forked_since = 1;
        pthread_cond_signal(&reaper.forked);
        if (!reaper.running) { // with every signal blocked, as the thread starts
            pthread_t thread;
            pthread_attr_t attributes;
            pthread_attr_init(&attributes);
            pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
            reaper.running = !pthread_create(&thread, &attributes, reaper_main, NULL);
            pthread_attr_destroy(&attributes);
        }
    }
    if (host) pthread_mutex_unlock(&reaper.lock);
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    errno = error;
    return host;
}

// The table's own signals (a terminal's, a hangup's), as the kernel sends them: SI_KERNEL, from
// nobody. Called by the workers and the broker alike.
static void send_kernel_signal(void *context, int64_t host, int64_t vfork_thread, int signal) {
    (void)context;
    LinuxSignalfdSiginfo info = {.ssi_signo = (uint32_t)signal, .ssi_code = SI_KERNEL};
    if (vfork_thread) queue_guest_signal(HOST_SIGNAL_VFORK, (pid_t)vfork_thread, (pid_t)host, &info);
    else queue_guest_signal(HOST_SIGNAL_PROCESS, (pid_t)host, 0, &info);
}

static const KernelProcessTableHost table_host = {
    .yield = yield_host, .alive = linux_host_alive, .wait = wait_children, .collect = reap_host_children,
    .notify = notify_parent, .signal = send_kernel_signal};

// Instance.open_handle (FUSE passthrough, a host file received in SCM_RIGHTS): a descriptor is a
// host file as it is; its own status flags say how it reads and writes, so `kflags` adds nothing.
static int open_handle(Instance *instance, int64_t handle, uint64_t kflags, GuestFdResource *out) {
    (void)instance;
    (void)kflags;
    return host_file_open((int)handle, NULL, &kernel_block_hooks, out);
}

// The instance: its process table and loopback network, in memory that the broker and every
// worker share, which the broker formats before it forks this process, its first.
static void open_instance(void) {
    KernelInstanceShared *shared =
        mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (shared == MAP_FAILED) fail("cannot make the process table");
    linux_broker_start(shared, &table_host);
    if (kernel_local_instance_init(&worker.instance, shared, 0, &table_host, kernel_wake_host(), NULL)) fail("cannot open the process table");
    worker.instance.instance.import_handle = linux_broker_import;
    worker.instance.instance.hold_handle = linux_broker_hold;
    worker.instance.instance.fetch_handle = linux_broker_fetch;
    worker.instance.instance.release_handle = linux_broker_release;
    worker.instance.instance.open_handle = open_handle;
    worker.process.instance = &worker.instance.instance;
    worker.process.futex_words = &host_words;
}

// ---- Threads and processes ----------------------------------------------------------------------

// What a new host thread reports to the clone that created it, before it runs guest code.
typedef struct {
    WorkerThread *thread;
    sem_t reported;
    int error;
    uint32_t tid;
} ThreadStart;

static void run_thread(WorkerThread *thread, const LinuxProgram *program, ThreadStart *start);
static int64_t start_thread(WorkerThread *child);

static void *thread_main(void *argument) {
    ThreadStart *start = argument;
    WorkerThread *thread = start->thread;
    thread->guest.tid = (uint32_t)gettid();
    run_thread(thread, NULL, start);
    free(thread);
    return NULL;
}

// A thread of this process (GUEST_CLONE_THREAD, with KernelCloneArgs and the guest tid): a host
// thread that starts in a copy of the caller's guest state, whose host tid it returns. It waits for the process lock, which the caller holds
// until its clone call is done, before it runs guest code.
static int64_t clone_thread(LinuxGuestThread *parent, const uint64_t args[6]) {
    KernelCloneArgs request = {args[0], args[1], args[2], args[3], args[4]};
    if ((request.flags & KERNEL_CLONE_SETTLS) && request.tls >= worker.space.high) return -LINUX_EPERM;
    WorkerThread *child = calloc(1, sizeof(*child));
    if (!child) return -LINUX_ENOMEM;
    child->guest.guest_fs = request.flags & KERNEL_CLONE_SETTLS ? request.tls : parent->guest_fs;
    kernel_task_clone(&child->task, &worker_thread(parent)->task);
    child->task.tid = (int32_t)args[5]; // the table's (kernel_clone_task)
    if (request.flags & KERNEL_CLONE_CHILD_CLEARTID)
        child->guest.clear_child_tid = (uint32_t *)(uintptr_t)request.child_tid;
    int error = worker.engine->clone(parent, &child->guest, request.stack);
    if (error) {
        free(child);
        return error;
    }
    return start_thread(child);
}

// Runs `child` on a new host thread, which waits for the process lock before it runs guest code,
// and links it into the process. Returns its host tid, or a negative Linux errno with `child` freed.
static int64_t start_thread(WorkerThread *child) {
    int error = 0;
    ThreadStart start = {.thread = child};
    pthread_attr_t attributes;
    pthread_t host;
    if (sem_init(&start.reported, 0, 0)) error = -LINUX_EAGAIN;
    else if (pthread_attr_init(&attributes)) error = -LINUX_EAGAIN;
    else {
        pthread_attr_setstacksize(&attributes, HOST_THREAD_STACK_BYTES);
        pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&host, &attributes, thread_main, &start)) error = -LINUX_EAGAIN;
        pthread_attr_destroy(&attributes);
    }
    if (error) {
        worker.engine->detach(&child->guest);
        free(child);
        return error;
    }
    while (sem_wait(&start.reported) && errno == EINTR) {}
    sem_destroy(&start.reported);
    if (start.error) return start.error; // the thread released itself
    ++worker.live_threads;
    kernel_task_link(&child->task); // attached now: it can be kicked
    return start.tid;
}

// The process ends: what it holds of the instance's tmpfs goes first (a host exit closes no guest
// file).
static _Noreturn void exit_process(int status) {
    kernel_vfs_exit(&worker.vfs);
    _exit(status);
}

// The calling guest thread ends. The last thread to end ends the process.
static _Noreturn void exit_thread(LinuxGuestThread *thread, int status) {
    KernelTask *task = &worker_thread(thread)->task;
    kernel_lock_acquire(task, KSYS_LOCK_ALL);
    kernel_task_exit(task); // its robust list first, as Linux's mm_release
    if (worker.live_threads == 1) {
        kernel_lock_release(task);
        exit_process(status);
    }
    --worker.live_threads;
    kernel_task_unlink(task);
    // CLONE_CHILD_CLEARTID: what pthread_join waits on, woken as Linux does (a shared futex).
    uint32_t *tid = thread->clear_child_tid;
    if (tid && writable((uintptr_t)tid, sizeof(*tid))) {
        __atomic_store_n(tid, 0, __ATOMIC_RELEASE);
        syscall(SYS_futex, tid, FUTEX_WAKE, 1, NULL, NULL, 0);
    }
    kernel_lock_release(task);
    longjmp(worker_thread(thread)->exit, 1);
}

// vfork (core/vfork.h): the child runs in this worker, on the calling thread, as a process of its
// own (WorkerVfork) until it calls execve, exits or a signal ends it; then the host forks, the new
// host process goes on as the child (or ends as it did), and the thread is the parent's again.
// The parent's other threads go on as the parent meanwhile. The thread blocks the host's signals
// while it moves between the two: its handler posts to the queues it moves.

// Gives back what a vfork child's process holds.
static void release_vfork_child(WorkerVfork *child) {
    for (WorkerVfork **link = &running_vforks; *link; link = &(*link)->next_running)
        if (*link == child) {
            *link = child->next_running;
            break;
        }
    if (kernel_vfork_release(&child->child)) free(child); // else a signalfd still names it
}

static int64_t start_vfork(KernelTask *task, const KernelCloneArgs *request) {
    LinuxGuestThread *thread = &task_thread(task)->guest;
    WorkerVfork *child = calloc(1, sizeof(*child));
    if (!child) return -LINUX_ENOMEM;
    child->guest_fs = thread->guest_fs;
    child->clear_child_tid = thread->clear_child_tid;
    sigset_t all, previous;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &previous);
    int error = kernel_vfork_start(task, &child->child, host_of(task), sockets_of(task), NULL);
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    if (error) {
        free(child);
        return error;
    }
    child->thread = gettid();
    child->next_running = running_vforks;
    running_vforks = child;
    if (request->flags & KERNEL_CLONE_SETTLS) thread->guest_fs = request->tls;
    thread->clear_child_tid = request->flags & KERNEL_CLONE_CHILD_CLEARTID ?
        (uint32_t *)(uintptr_t)request->child_tid : NULL;
    if (request->stack) worker.process.abi->set_stack_pointer(task->regs, request->stack);
    return 0;
}

// The vfork child became host process `pid` (or failed to, a negative errno): the calling thread
// is its parent's again, and the parent's clone returns the child's guest pid.
static int64_t finish_vfork(KernelTask *task, int64_t pid) {
    LinuxGuestThread *thread = &task_thread(task)->guest;
    WorkerVfork *child = vfork_child(task->process);
    sigset_t all, previous;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &previous);
    kernel_vfork_join(task, &pid);
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    thread->guest_fs = child->guest_fs;
    thread->clear_child_tid = child->clear_child_tid;
    release_vfork_child(child);
    return pid;
}

// A signal's default action ended the vfork child the thread runs (kernel_vfork_killed), as the
// thread delivered it with the guest's registers at `regs`: the child becomes a host process only
// to die of it, and the thread goes on as the parent, its clone returning the child's pid, with
// its own signals delivered. Called with the delivery's locks held, which grow to all of them.
static void end_killed_vfork(KernelTask *task, GuestContext *regs) {
    int signal = kernel_vfork_killed(task->process);
    kernel_lock_release(task);
    kernel_lock_acquire(task, KSYS_LOCK_ALL);
    pid_t pid = fork_child(task, task->process->pid);
    if (!pid) die_by_signal(signal);
    task->regs = regs;
    int64_t result = finish_vfork(task, pid < 0 ? -errno : pid);
    worker.process.abi->syscall_return(regs, result);
    task->regs = regs;
    kernel_signal_deliver(task);
}

// In the host process a vfork child became: each vfork child of the chain (core/vfork.h,
// kernel_vfork_become), the child's own last, whose descriptors and file state are this
// process's by then.
static void release_vfork_chain(void *saved, KernelVforkChild *child) {
    (void)saved;
    release_vfork_child((WorkerVfork *)child);
}

// The calling thread is now the only one of a new host process, guest process `pid`, in the
// middle of a system call whose locks it holds. A vfork child's process becomes the host
// process's own (worker.process, worker.files, worker.kernel_files), which no other thread uses
// any more.
static void become_child_process(KernelTask *task, int32_t pid) {
    kernel_locks_after_fork(task);
    guest_vdso_clock_forked();
    // What the other threads' sleeping waits held would keep their descriptions open here.
    kernel_epoll_forked();
    // The vfork children of the other threads are not in this process: their descriptors go.
    // This thread's own (the chain it runs) become this process (kernel_vfork_become).
    pid_t parent_thread = (pid_t)task_thread(task)->guest.tid;
    for (WorkerVfork **link = &running_vforks; *link;) {
        WorkerVfork *other = *link;
        if (other->thread == parent_thread) {
            link = &other->next_running;
            continue;
        }
        *link = other->next_running;
        guest_fd_table_close_all(&other->child.files);
    }
    task_thread(task)->guest.tid = (uint32_t)gettid();
    worker.live_threads = 1;
    KernelVforkChild *child = kernel_vfork_child(task->process);
    if (child) {
        guest_fd_table_restore(&worker.files, &child->files);
        kernel_files_move(&worker.kernel_files, &child->kernel_files);
    }
    kernel_vfork_become(task, &worker.process, release_vfork_chain);
    kernel_task_alone(task);
    linux_broker_watch(); // the watch it inherited names its parent
    linux_keeper_forked(); // the keeper does not survive fork
    async_watch.tid = 0;
    pthread_mutex_init(&async_watch.lock, NULL);
    kernel_local_instance_forked(&worker.instance);
    kernel_process_forked(task, pid, getpid(), gettid());
    kernel_files_after_fork(&worker.kernel_files, 1);
}

// A new process (GUEST_FORK, with KernelCloneArgs and the guest pid): with CLONE_VM, a vfork child
// (start_vfork); otherwise a host fork of this worker, in which the calling thread is the only one
// and continues on `stack` when one is given. Returns the host pid in the parent.
static int64_t fork_process(KernelTask *task, const uint64_t args[6]) {
    LinuxGuestThread *thread = &task_thread(task)->guest;
    KernelCloneArgs request = {args[0], args[1], args[2], args[3], args[4]};
    if ((request.flags & KERNEL_CLONE_SETTLS) && request.tls >= worker.space.high) return -LINUX_EPERM;
    if (!task->regs) return -LINUX_ENOSYS; // the engine always hands them over
    if (request.flags & KERNEL_CLONE_VM) return start_vfork(task, &request);
    pid_t pid = fork_child(task, (int32_t)args[5]);
    if (pid < 0) return -errno;
    if (pid) return pid;
    become_child_process(task, (int32_t)args[5]);
    keep_shared_memory(); // inherited (a vfork child's execve starts with none)
    if (request.flags & KERNEL_CLONE_SETTLS) thread->guest_fs = request.tls;
    thread->clear_child_tid = request.flags & KERNEL_CLONE_CHILD_CLEARTID ?
        (uint32_t *)(uintptr_t)request.child_tid : NULL;
    if (request.stack) worker.process.abi->set_stack_pointer(task->regs, request.stack);
    return 0;
}

// The program prepared, once it replaced the old one: valid until it starts.
static LinuxPreparedProgram current_program;

// What /proc shows of the program now running.
static void set_process_info(void) {
    kernel_program_show(&worker.vfs, &current_program.program);
}

// A guest thread that another thread's execve ends (KernelTask.exiting) at a safe point, with the
// process lock held. It goes without returning to the guest.
static _Noreturn void end_thread(LinuxGuestThread *thread) {
    kernel_lock_release(&worker_thread(thread)->task);
    exit_thread(thread, 0);
}

// execve (GUEST_EXECVE: path, argv, envp). Everything that can fail is checked before the other
// threads end (kernel_exec_end_threads) and the old program is unmapped; after that, the new
// program starts on this thread and the call does not return. A vfork child is alone in the
// process it becomes. When another thread's execve ends this one meanwhile, the dispatcher ends
// it as the call returns.
static int64_t exec_program(KernelTask *task, const uint64_t args[6]) {
    LinuxGuestThread *thread = &task_thread(task)->guest;
    LinuxPreparedProgram prepared = {0};
    KernelFiles *files = kernel_files_of(task);
    int error = kernel_exec_copy(files, memory(), args[0], args[1], args[2], &prepared.program.exec);
    if (!error) error = kernel_program_prepare(files, GUEST_X86_64, &prepared.program);
    if (!error && kernel_vfork_active(task->process)) {
        // The vfork child becomes a process of its own, which runs the new program.
        int32_t child = task->process->pid;
        pid_t pid = fork_child(task, child);
        if (pid < 0) error = -errno;
        else if (pid) {
            linux_program_release(&prepared);
            return finish_vfork(task, pid);
        } else {
            become_child_process(task, child);
        }
    }
    if (!error && !kernel_vfork_active(task->process)) error = kernel_exec_end_threads(task);
    if (error) {
        linux_program_release(&prepared);
        return error;
    }

    kernel_process_exec(task, &prepared.program.exec);
    worker.engine->exec();
    linux_memory_reset(&worker.space);
    guest_fd_close_on_exec(&worker.files);
    kernel_signal_on_exec(task);
    thread->guest_fs = 0;
    thread->clear_child_tid = NULL;
    linux_program_release(&current_program);
    current_program = prepared;
    LinuxProgram program;
    if (linux_program_install(&worker.space, &current_program, &worker.cpu_aux, &program)) die_by_signal(SIGSEGV);
    set_process_info();
    kernel_lock_release(task);
    worker.engine->enter(thread, &program);
    abort(); // enter does not return
}

// Ports the host may reach the guest's sockets at (ELFRUN_PUBLISH), as docker -p takes them:
// "[ADDRESS:]HOST_PORT:GUEST_PORT[/tcp|/udp]", separated by commas.
static void publish_ports(const char *list) {
    char spec[64];
    while (list && *list) {
        size_t length = strcspn(list, ",");
        KernelLoopbackName name;
        if (length >= sizeof(spec)) fail("ELFRUN_PUBLISH: an entry is too long");
        memcpy(spec, list, length);
        spec[length] = 0;
        if (kernel_loopback_parse_publish(spec, &name) ||
            worker.instance.instance.loopback(&worker.instance.instance, KERNEL_LOOPBACK_PUBLISH, &name, &name))
            fail("ELFRUN_PUBLISH must be [ADDRESS:]HOST_PORT:GUEST_PORT[/tcp|/udp],... with each guest port once");
        list += length + (list[length] == ',');
    }
}

// The test-only operation (core/guest.h): a descriptor's host file descriptor, or one imported from
// another process of the instance through its broker.
static int64_t test_handle(GuestFdTable *table, const uint64_t args[6]) {
    if (!worker.test_hooks) return -LINUX_ENOSYS;
    if (args[0] == GUEST_TEST_HOST_HANDLE) {
        const GuestFdResource *file = guest_fd_get(table, (int)args[1]);
        int fd = file ? host_file_fd(file) : -1;
        return fd >= 0 ? fd : -LINUX_EBADF;
    }
    Instance *instance = worker.process.instance;
    int64_t fd;
    int error = instance->import_handle(instance, (int32_t)args[2], (int64_t)args[3], &fd);
    GuestFdResource file;
    if (!error) error = instance->open_handle(instance, fd, KOPEN_RDWR, &file);
    return error ? error : guest_fd_add(table, file, GUEST_FD_CLOEXEC);
}

static int64_t operation(KernelTask *task, GuestOperation op, const uint64_t args[6]) {
    LinuxGuestThread *thread = &task_thread(task)->guest;
    switch (op) {
    case GUEST_MMAP: return map(files_of(task), args);
    case GUEST_MUNMAP: return linux_memory_unmap(&worker.space, args[0], args[1]);
    case GUEST_MPROTECT: return linux_memory_protect(&worker.space, args[0], args[1], args[2]);
    case GUEST_MREMAP: return linux_memory_remap(&worker.space, args);
    case GUEST_MADVISE: return linux_memory_advise(&worker.space, args[0], args[1], args[2]);
    case GUEST_MINCORE: return linux_memory_mincore(&worker.space, args[0], args[1], args[2]);
    case GUEST_MSYNC: return linux_memory_sync(&worker.space, args[0], args[1], args[2]);
    case GUEST_BRK: return (int64_t)linux_memory_brk(&worker.space, args[0]);
    case GUEST_ARCH_PRCTL: return arch_control(thread, args[0], args[1]);
    case GUEST_SET_TID_ADDRESS: // core/ answers with the guest tid
        thread->clear_child_tid = (uint32_t *)(uintptr_t)args[0];
        return 0;
    case GUEST_CLONE_THREAD: return clone_thread(thread, args);
    case GUEST_FORK: return fork_process(task, args);
    case GUEST_EXECVE: return exec_program(task, args);
    case GUEST_PIPE: return make_pipe(files_of(task), args[0], args[1]);
    case GUEST_TIMERFD_CREATE: return kernel_timerfd_create(files_of(task), (int)(uint32_t)args[0], (unsigned)args[1]);
    case GUEST_TIMERFD_SET: return kernel_timerfd_settime_guest(files_of(task), memory(), args);
    case GUEST_TIMERFD_GET: return kernel_timerfd_gettime_guest(files_of(task), memory(), args);
    case GUEST_CLOCK_GETTIME: case GUEST_CLOCK_GETRES: case GUEST_GETTIMEOFDAY: case GUEST_TIME:
        return linux_clock_operation(memory(), op, args, sample_clock);
    case GUEST_NANOSLEEP: return blocking_syscall(task, SYS_nanosleep, args);
    case GUEST_CLOCK_NANOSLEEP: return sleep_until(task, args);
    case GUEST_FUTEX: return futex(task, args);
    case GUEST_GETRANDOM: return blocking_syscall(task, SYS_getrandom, args);
    case GUEST_YIELD: return host_result(sched_yield());
    case GUEST_GETRUSAGE: return resource_usage((int32_t)args[0], args[1]);
    case GUEST_TEST_HANDLE: return test_handle(files_of(task), args);
    default:
        if (op >= GUEST_SOCKET && op <= GUEST_RECVMSG) return guest_socket_operation(sockets_of(task), op, args);
        return -LINUX_ENOSYS;
    }
}

static const GuestHost host = {
    .files = &worker.files,
    .events = &host_events,
    .kernel_files = &worker.kernel_files,
    .operation = operation,
};

// Whether munmap ends the thread: musl's __unmapself unmaps the thread's own stack, then calls
// exit(0) without touching it. The thread ends here instead of going back to the guest: an
// engine that runs anything on the guest's stack on the way (a safe point that a kick or a signal
// stops it at) would fault on the unmapped stack. As windows/worker.c does.
static int unmap_exits_thread(const GuestSyscall *call) {
    static const unsigned char tail[] = {0x48, 0x31, 0xff, 0xb8, 0x3c, 0, 0, 0, 0x0f, 0x05};
    size_t mask = memory()->page_size - 1;
    size_t size = (call->args[1] + mask) & ~mask;
    uint64_t rip = call->regs->rip;
    return call->regs->rsp - call->args[0] < size &&
           guest_memory_prefix(memory(), (GuestAddress){rip}, sizeof(tail), GUEST_READ | GUEST_EXEC) == sizeof(tail) &&
           !memcmp(guest_memory_data(memory(), rip), tail, sizeof(tail));
}

// core takes the locks of the call's class and returns with them held; it also ends a thread
// that another thread's execve ends (GUEST_EXIT_THREAD).
static void handle_syscall(LinuxGuestThread *thread, GuestSyscall *call) {
    KernelTask *task = &worker_thread(thread)->task;
    guest_vdso_clock_tick(); // the vDSO's clocks kept current, before the call takes any lock
    GuestSyscallResult result = linux_x86_64_syscall(task, host_of(task), call);
    if (call->number == 11 && result.value == 0 && !result.exited && unmap_exits_thread(call))
        result.exited = GUEST_EXIT_THREAD;
    if (result.exited && kernel_vfork_active(task->process)) {
        // A vfork child that exits becomes a process only to end with its status.
        pid_t pid = fork_child(task, task->process->pid);
        if (!pid) _exit((int)result.value);
        result = (GuestSyscallResult){.value = finish_vfork(task, pid < 0 ? -errno : pid)};
    }
    if (!result.exited) {
        kernel_syscall_exit(task, call->number, result.value);
        if (kernel_vfork_killed(task->process)) end_killed_vfork(task, call->regs);
        kernel_signal_park(task, call->regs); // a snapshot is being taken (take_snapshot)
    }
    kernel_lock_release(task);
    if (result.exited == GUEST_EXIT_PROCESS) exit_process((int)result.value);
    if (result.exited == GUEST_EXIT_THREAD) exit_thread(thread, (int)result.value);
}

// A safe point of the guest thread (LinuxEngineConfig.safe_point): its pending signals delivered,
// or the fault of its instruction; or its end, when another thread's execve ends it.
static void safe_point(LinuxGuestThread *thread, GuestContext *regs, const LinuxGuestFault *fault) {
    KernelTask *task = &worker_thread(thread)->task;
    // A fault the guest cannot handle: the engine has no guest registers to give its handler. It
    // ends the process, or a vfork child alone.
    int fatal = fault && !fault->precise;
    if (fatal && !kernel_vfork_active(task->process)) die_by_signal(fault->signal);
    kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
    if (task->exiting) end_thread(thread);
    atomic_store(&thread->interrupted, 0); // kicks that come from here on stop it again
    task->regs = regs;
    if (fatal) kernel_vfork_kill(task->process, fault->signal);
    else if (fault) kernel_signal_fault(task, fault->signal, fault->code, fault->address);
    else kernel_signal_deliver(task);
    if (kernel_vfork_killed(task->process)) end_killed_vfork(task, regs);
    kernel_signal_park(task, regs); // a snapshot is being taken (take_snapshot)
    task->regs = NULL;
    kernel_lock_release(task);
}

// The host thread's part in running a guest thread, on a dispatch stack inside its own stack, so
// that exit_thread's longjmp goes back up the same stack. `program` starts a process; without one
// the thread continues where clone left it, once its creator's clone call is done.
static __attribute__((noinline)) _Noreturn void run_on_dispatch_stack(WorkerThread *thread,
                                                                      const LinuxProgram *program,
                                                                      ThreadStart *start) {
    _Alignas(16) unsigned char dispatch[DISPATCH_STACK_BYTES];
    int error = worker.engine->attach(&thread->guest, dispatch + sizeof(dispatch));
    if (!error && thread->restored) {
        error = worker.engine->restore(&thread->guest, thread->restored, thread->restored_size);
        free(thread->restored);
        thread->restored = NULL;
    }
    if (start) {
        start->error = error;
        start->tid = thread->guest.tid;
        sem_post(&start->reported); // `start` belongs to the creator from here on
    }
    if (error) {
        if (!start) fail("cannot start the guest thread");
        longjmp(thread->exit, 1);
    }
    if (program) worker.engine->enter(&thread->guest, program);
    kernel_lock_acquire(&thread->task, KSYS_LOCK_ALL); // the creator's clone call is done
    kernel_lock_release(&thread->task);
    worker.engine->resume(&thread->guest);
    abort(); // enter and resume do not return
}

// Runs `thread` on this host thread until the guest thread ends.
static void run_thread(WorkerThread *thread, const LinuxProgram *program, ThreadStart *start) {
    if (!setjmp(thread->exit)) run_on_dispatch_stack(thread, program, start);
    worker.engine->detach(&thread->guest);
}

static void install_standard_streams(void) {
    for (int fd = 0; fd < 3; ++fd) {
        int copy = fcntl(fd, F_DUPFD_CLOEXEC, 3);
        if (copy < 0) continue; // a closed standard stream stays closed in the guest
        GuestFdResource stream;
        if (host_file_open(copy, NULL, &kernel_block_hooks, &stream) || guest_fd_install(&worker.files, fd, stream, 0) < 0)
            fail("cannot install the standard streams");
        // The host's controlling terminal is the guest's first session's too (core/sys_process.h,
        // "Terminals"); the host's session and groups stay as they are.
        if (isatty(fd) && tcgetsid(fd) == getsid(0) && !worker.host_terminal)
            worker.host_terminal = kernel_terminal_inherit(&worker.main_thread.task, &stream);
    }
}

// /dev/tty (KernelDevFs.open_terminal): the guest's controlling terminal `terminal`, a device
// number as file_terminal (host/posix/host_file.c) gives it. A pseudo-terminal replica opens by
// its name; any other terminal only when it is the host's own controlling terminal.
static int open_terminal(uint32_t terminal, uint64_t kflags, KernelOpened *out) {
    enum { PTS_MAJOR = 136, PTS_MAJORS = 8 };
    unsigned major_number = (terminal >> 8) & 0xfff, minor_number = (terminal & 0xff) | ((terminal >> 12) & 0xfff00);
    int flags = host_open_flags(kflags);
    if (flags < 0) return -LINUX_EINVAL;
    int fd;
    if (major_number >= PTS_MAJOR && major_number < PTS_MAJOR + PTS_MAJORS) {
        char path[32];
        snprintf(path, sizeof(path), "/dev/pts/%u", (major_number - PTS_MAJOR) * 256 + minor_number);
        fd = open(path, flags);
    } else {
        unsigned device = 0;
        fd = open("/dev/tty", flags);
        // TIOCGDEV answers in the kernel's dev_t: 12 bits of major, 20 of minor.
        if (fd >= 0 && (ioctl(fd, TIOCGDEV, &device) || (device >> 20) != major_number ||
                        (device & 0xfffff) != minor_number)) {
            close(fd);
            return -LINUX_ENXIO;
        }
    }
    if (fd < 0) return errno == ENOENT ? -LINUX_ENXIO : (int)host_result(-1);
    *out = (KernelOpened){0};
    return host_file_open(fd, NULL, &kernel_block_hooks, &out->resource);
}

static int random_bytes(void *buffer, size_t length) {
    for (size_t done = 0; done < length;) {
        ssize_t count = getrandom((unsigned char *)buffer + done, length - done, 0);
        if (count < 0 && errno != EINTR) return -LINUX_EIO;
        if (count > 0) done += (size_t)count;
    }
    return 0;
}

// The process /proc/self is: the calling thread's (a vfork child's on its thread).
static int64_t process_id(void) { return kernel_current ? kernel_current->process->pid : worker.process.pid; }
static int64_t parent_process_id(void) {
    int32_t parent = kernel_ptable_parent(processes(), (int32_t)process_id());
    return parent < 0 ? 0 : parent;
}

// The guest's mount table: its root directory, the kernel's file systems, and the lower layers
// below / and /dev.
// The cache policy of the root's directories (ELFRUN_ROOT_CACHE), `confined` when the root is
// not the host's own.
static int root_cache_policy(int confined) {
    const char *value = getenv("ELFRUN_ROOT_CACHE");
    if (!value || !*value) return confined ? KERNEL_FS_CACHE_TRUST : KERNEL_FS_CACHE_REVALIDATE;
    if (!strcmp(value, "trust")) return KERNEL_FS_CACHE_TRUST;
    if (!strcmp(value, "revalidate")) return KERNEL_FS_CACHE_REVALIDATE;
    if (!strcmp(value, "none")) return KERNEL_FS_CACHE_NONE;
    fail("ELFRUN_ROOT_CACHE must be trust, revalidate or none");
    return KERNEL_FS_CACHE_NONE;
}

static void mount_file_systems(void) {
    KernelFiles *files = &worker.kernel_files;
    kernel_files_init(files, &worker.files, GUEST_X86_64, &kernel_block_hooks);
    const char *root = getenv("ELFRUN_ROOT");
    if (!root || !*root) root = "/";
    if (dir_fs_init(&worker.root, root, &kernel_block_hooks)) fail("cannot open the root directory (ELFRUN_ROOT)");
    worker.root.cache = root_cache_policy(worker.root.confined);
    const char *upper = getenv("ELFRUN_ROOT_UPPER");
    if (upper && *upper) {
        if (dir_fs_init(&worker.upper, upper, &kernel_block_hooks))
            fail("cannot open the upper directory (ELFRUN_ROOT_UPPER)");
        worker.upper.cache = root_cache_policy(worker.upper.confined);
        KernelFsLayer lower = {&dir_fs_ops, &worker.root, dir_fs_root(&worker.root)};
        KernelFsLayer changes = {&dir_fs_ops, &worker.upper, dir_fs_root(&worker.upper)};
        if (kernel_overlayfs_init(&worker.overlay, changes, &lower, 1) ||
            !kernel_files_mount(files, "/", &kernel_overlayfs_ops, &worker.overlay,
                                kernel_overlayfs_root(&worker.overlay), 0))
            fail("cannot mount the root overlay (ELFRUN_ROOT_UPPER)");
    } else if (!kernel_files_mount(files, "/", &dir_fs_ops, &worker.root, dir_fs_root(&worker.root), 0)) {
        fail("cannot mount the root directory (ELFRUN_ROOT)");
    }
    kernel_vfs_init(&worker.vfs, GUEST_X86_64,
                    KERNEL_VFS_MOUNT_PROC | KERNEL_VFS_MOUNT_DEV | KERNEL_VFS_MOUNT_SYS | KERNEL_VFS_MOUNT_IDENTITY,
                    memory(), &worker.files, random_bytes, process_id, parent_process_id);
    worker.vfs.proc.instance = &worker.instance.instance;
    worker.vfs.dev.open_terminal = open_terminal;
    if (kernel_vfs_mount(&worker.vfs, files)) fail("cannot mount the kernel's file systems");
    // /dev/shm is the instance's: every process of it sees the same files.
    if (kernel_vfs_join(&worker.vfs, &worker.instance.instance)) fail("cannot mount /dev/shm");
    if (dir_fs_init(&worker.devices, "/dev", &kernel_block_hooks)) fail("cannot open the host's /dev");
    worker.host_devices = (KernelMount){
        .prefix = "/dev", .ops = &dir_fs_ops, .fs = &worker.devices, .root = dir_fs_root(&worker.devices)};
    for (unsigned i = 0; i < files->mount_count; ++i) {
        KernelMount *mount = &files->mounts[i];
        if (!strcmp(mount->prefix, "/")) mount->fallback = &worker.vfs.etc;
        else if (!strcmp(mount->prefix, worker.host_devices.prefix)) mount->fallback = &worker.host_devices;
    }
    // core/ applies the guest's umask to what the guest creates.
    umask(0);
    char directory[KERNEL_PATH_MAX];
    if (!worker.root.confined && getcwd(directory, sizeof(directory))) kernel_files_chdir(files, directory);
}

// The text of a DNS rules file (ELFRUN_DNS=rules:FILE); fails the worker when it cannot be read.
static char *read_dns_rules(const char *path) {
    enum { RULES_MAX = 1 << 20 };
    FILE *file = fopen(path, "rb");
    char *text = file ? malloc(RULES_MAX + 1) : NULL;
    size_t size = text ? fread(text, 1, RULES_MAX + 1, file) : 0;
    const char *wrong = !text || ferror(file) ? strerror(errno)
                      : size > RULES_MAX      ? "larger than 1 MiB"
                      : memchr(text, 0, size) ? "not text"
                                              : NULL;
    if (file) fclose(file);
    if (wrong) {
        fprintf(stderr, "elfrun-linux: ELFRUN_DNS: cannot read the rules file %s: %s\n", path, wrong);
        _exit(EXIT_WORKER_FAILURE);
    }
    text[size] = 0;
    return text;
}

// ELFRUN_EGRESS says where the guest's network traffic goes (kernel_egress_parse); unset, it goes
// directly. The setting may hold a proxy's credentials, so it leaves the environment the guest
// starts with, and its text is wiped from the worker's memory.
//
// ELFRUN_DNS is the DNS rules (kernel_egress_set_dns, core/net/dns.h), or rules:FILE for a file of
// them; unset, every query is routed as any datagram. fake-ip's names go in the instance's table,
// which every worker of the instance shares (open_process_table).
static void configure_egress(void) {
    char *spec = getenv("ELFRUN_EGRESS");
    const char *message = kernel_egress_parse(spec, &worker.egress);
    if (message) fail(message);
    if (spec) {
        memset(spec, 0, strlen(spec));
        unsetenv("ELFRUN_EGRESS");
    }
    const char *dns = getenv("ELFRUN_DNS");
    const char *path = dns ? kernel_dns_rules_file(dns) : NULL;
    char *rules = path ? read_dns_rules(path) : NULL;
    unsigned line = 0;
    message = kernel_egress_set_dns(&worker.egress, rules ? rules : dns, &line);
    free(rules);
    if (!message) {
        line = 0;
        message = kernel_egress_attach(&worker.egress, worker.instance.instance.dns_map);
    }
    if (message) {
        if (line) fprintf(stderr, "elfrun-linux: ELFRUN_DNS%s%s, line %u: %s\n", path ? " " : "", path ? path : "", line,
                          message);
        else fprintf(stderr, "elfrun-linux: ELFRUN_DNS: %s\n", message);
        _exit(EXIT_WORKER_FAILURE);
    }
    unsetenv("ELFRUN_DNS");
    worker.instance.instance.egress = kernel_egress_of(&worker.egress);
}

// The lowest address any mapping of this process starts at. The worker (a PIE), its heap,
// libraries and stacks all lie above it, and the kernel places later host mappings top-down
// below the stack, far above it. Guest memory goes below it.
static uint64_t lowest_mapping(void) {
    int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    char buffer[4096];
    ssize_t size = read(fd, buffer, sizeof(buffer) - 1);
    close(fd);
    if (size <= 0) return 0;
    buffer[size] = 0;
    // The file lists mappings in address order: the first line has the lowest start.
    return strtoull(buffer, NULL, 16);
}

static void show_cpu(void);

// The engine's settings (x86_shadow_configure): its instruction policy from ELFRUN_INSN_POLICY,
// and the CPU the guest is shown (abi/cpu_model.h) from ELFRUN_CPU,
// the host's when it is unset. CPUID, XGETBV, the auxiliary vector and /proc/cpuinfo all show
// the CPU, and a named baseline is the guest's instruction set: the engine raises SIGILL for what
// it lacks, and emulates what of it the host lacks where it can (arch/x86_64/insn_isa.h). A
// restored process is shown the CPU its snapshot recorded instead (restore_snapshot).
static void configure_engine(LinuxEngineConfig *config, int restore) {
    const char *engine = getenv("ELFRUN_ENGINE");
    if (engine && (!strcmp(engine, "aot") || !strcmp(engine, "aot-wait")))
        fprintf(stderr, "elfrun-linux: ELFRUN_ENGINE=%s: the AOT engine is retired; the shadow engine runs\n", engine);
    else if (engine && *engine && strcmp(engine, "shadow"))
        fail("ELFRUN_ENGINE must be shadow");
    const char *message = x86_shadow_configure(getenv("ELFRUN_INSN_POLICY"), restore ? NULL : getenv("ELFRUN_CPU"),
                                               &config->insn_policy, &worker.cpu);
    if (message) fail(message);
    show_cpu();
}

// Starts the engine, before the guest does.
static const LinuxEngine *start_engine(const LinuxEngineConfig *config) {
    const char *error = linux_shadow_engine.init(config);
    if (error) fail(error);
    return &linux_shadow_engine;
}

// What the auxiliary vector, /proc/cpuinfo and the signal frames show of worker.cpu.
static void show_cpu(void) {
    if (kernel_signal_set_cpu(&worker.process, &worker.cpu)) fail("the guest's CPU has no signal frame layout");
    guest_cpu_auxv(&worker.cpu, &worker.cpu_aux);
    guest_cpu_features_text(&worker.cpu, worker.cpu_features, sizeof(worker.cpu_features));
    worker.vfs.proc.cpu_features = worker.cpu_features;
}

// ---- Snapshots (core/snapshot.h, refactor/11-snapshot.md) ----------------------------------------
//
// Taking one: a line "snapshot FILE" on the control FIFO (ELFRUN_CONTROL) stops every guest thread
// where it reaches the kernel (kernel_signal_freeze; the threads park in handle_syscall and
// safe_point), writes the snapshot to FILE.partial, renames it FILE once it is whole, and lets the
// threads go on; "snapshot-exit FILE" ends the process instead, with status 0. A snapshot that
// cannot be taken says why on stderr, and the process goes on. Restoring one: elfrun-linux
// --restore FILE continues the process in this worker, with its pid and tids, and with the
// worker's standard streams, root directory (ELFRUN_ROOT, and ELFRUN_ROOT_UPPER for an overlay
// root, which the snapshot records as its layers) and host CPU in place of the ones it was taken
// with.

// The instruction set the engines hold the guest to (X86InsnPolicy.isa), which a snapshot records.
static GuestIsaPolicy guest_isa;

static int write_all(void *context, const void *data, size_t size) {
    int fd = *(const int *)context;
    for (size_t done = 0; done < size;) {
        ssize_t count = write(fd, (const char *)data + done, size - done);
        if (count < 0 && errno != EINTR) return -errno;
        if (count > 0) done += (size_t)count;
    }
    return 0;
}

static int untouched_pages(void *host, uint64_t start, uint64_t size, unsigned char *map) {
    (void)host;
    return linux_memory_untouched(start, size, map);
}

static void thread_state(void *host, KernelTask *task, uint64_t *tls, uint64_t *clear_child_tid) {
    (void)host;
    LinuxGuestThread *thread = &task_thread(task)->guest;
    *tls = thread->guest_fs;
    *clear_child_tid = (uint64_t)(uintptr_t)thread->clear_child_tid;
}

// The control thread's task: not one of the process's threads, but it holds the process's locks
// as one would while it stops them and writes the snapshot.
static KernelTask control_task = {.process = &worker.process};

// Writes the snapshot of the process to `path`.partial, and renames it `path` once it is whole;
// then lets the process go on, or ends it with `then_exit`.
static void take_snapshot(const char *path, int then_exit) {
    char partial[KERNEL_PATH_MAX];
    int fd = snprintf(partial, sizeof(partial), "%s.partial", path) < (int)sizeof(partial)
                 ? open(partial, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600) : -1;
    if (fd < 0) {
        fprintf(stderr, "elfrun-linux: no snapshot: cannot create %s.partial: %s\n", path, strerror(errno));
        return;
    }
    const char *same_cpu = getenv("ELFRUN_SNAPSHOT_SAME_CPU");
    MmSpace space = linux_memory_view(&worker.space);
    KernelSnapshotSave save = {
        .process = &worker.process, .files = &worker.kernel_files, .memory = &space,
        .brk_start = worker.space.brk_start, .brk = worker.space.brk, .cpu = &worker.cpu,
        .isa = &guest_isa, .same_cpu_only = same_cpu && !strcmp(same_cpu, "1"),
        .proc = &worker.vfs.proc, .untouched = untouched_pages, .thread_state = thread_state};
    SnapshotWriter writer;
    snapshot_writer_init(&writer, write_all, &fd);
    int error = kernel_snapshot_take(&control_task, &save, &writer);
    snapshot_writer_release(&writer);
    if (!error && fsync(fd)) error = kernel_snapshot_fail(save.message, sizeof(save.message), -errno, "cannot write %s", partial);
    close(fd);
    if (!error && rename(partial, path))
        error = kernel_snapshot_fail(save.message, sizeof(save.message), -errno, "cannot rename %s", partial);
    if (error) {
        unlink(partial);
        fprintf(stderr, "elfrun-linux: no snapshot: %s\n", save.message);
    } else if (then_exit) {
        _exit(0);
    }
    kernel_snapshot_resume(&control_task);
}

// The control thread: reads commands from the FIFO, one a line. It takes no signal: the guest's go
// to its own threads.
// It reads with read(), not stdio: a fork flushes every stdio stream (fork_host), and would wait
// for one this thread sleeps reading from.
static void *control_main(void *argument) {
    int fd = (int)(intptr_t)argument;
    kernel_current = &control_task; // what the waits it makes let go of (HostThread.wait_signal)
    char line[KERNEL_PATH_MAX + 32];
    size_t used = 0;
    for (;;) {
        ssize_t count = read(fd, line + used, sizeof(line) - 1 - used);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return NULL;
        used += (size_t)count;
        char *end;
        while ((end = memchr(line, '\n', used))) {
            *end = 0;
            if (!strncmp(line, "snapshot ", 9)) take_snapshot(line + 9, 0);
            else if (!strncmp(line, "snapshot-exit ", 14)) take_snapshot(line + 14, 1);
            else if (*line) fprintf(stderr, "elfrun-linux: unknown control command: %s\n", line);
            used -= (size_t)(end + 1 - line);
            memmove(line, end + 1, used);
        }
        if (used == sizeof(line) - 1) used = 0; // a line longer than any command
    }
}

// ELFRUN_CONTROL names the control FIFO, which the worker makes when it is not there.
static void start_control(void) {
    const char *path = getenv("ELFRUN_CONTROL");
    if (!path || !*path) return;
    if (mkfifo(path, 0600) && errno != EEXIST) fail("cannot make the control FIFO (ELFRUN_CONTROL)");
    // Open for writing too, so that the FIFO never reads as ended between two writers.
    int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0) fail("cannot open the control FIFO (ELFRUN_CONTROL)");
    sigset_t all, previous;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &previous);
    pthread_t thread;
    int error = pthread_create(&thread, NULL, control_main, (void *)(intptr_t)fd);
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    if (error) fail("cannot start the control thread");
    pthread_detach(thread);
}

// The threads of the process being restored, the first to run on the main host thread.
static struct {
    WorkerThread **threads;
    size_t count;
} restoring;

static int restore_thread(KernelSnapshotRestore *restore, const KernelSnapshotThreadRecord *record, KernelTask **task) {
    (void)restore;
    if (record->tls >= worker.space.high) return -LINUX_EINVAL;
    WorkerThread **threads = realloc(restoring.threads, (restoring.count + 1) * sizeof(*threads));
    if (!threads) return -LINUX_ENOMEM;
    restoring.threads = threads;
    WorkerThread *thread = restoring.count ? calloc(1, sizeof(*thread)) : &worker.main_thread;
    unsigned char *regs = malloc(record->regs_size ? record->regs_size : 1);
    if (!thread || !regs) {
        if (thread != &worker.main_thread) free(thread);
        free(regs);
        return -LINUX_ENOMEM;
    }
    memcpy(regs, record->regs, record->regs_size);
    thread->restored = regs;
    thread->restored_size = record->regs_size;
    thread->guest.guest_fs = record->tls;
    thread->guest.clear_child_tid = (uint32_t *)(uintptr_t)record->clear_child_tid;
    thread->task = (KernelTask){.process = &worker.process};
    threads[restoring.count++] = thread;
    *task = &thread->task;
    return 0;
}

// Restores the snapshot at `path` into the empty process, and shows and holds the guest to the CPU
// it recorded. ELFRUN_SNAPSHOT_REMAP lists the mounts that stand for the snapshot's whatever they
// are (KernelSnapshotRestore.remap).
static void restore_snapshot(const char *path, X86InsnPolicy *policy) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    struct stat status;
    void *data = fd < 0 || fstat(fd, &status) || !status.st_size ? MAP_FAILED :
        mmap(NULL, (size_t)status.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (data == MAP_FAILED) {
        fprintf(stderr, "elfrun-linux: cannot read %s\n", path);
        _exit(EXIT_WORKER_FAILURE);
    }
    GuestCpuModel host;
    if (guest_cpu_host(GUEST_X86_64, &host)) fail("cannot read the host CPU's features");
    MmSpace space = linux_memory_view(&worker.space);
    KernelSnapshotRestore restore = {
        .process = &worker.process, .files = &worker.kernel_files, .memory = &space, .proc = &worker.vfs.proc,
        .epolls = host_events_registry(), .block = &kernel_block_hooks, .host_cpu = &host,
        .translator = &x86_isa_translator,
        .host_kinds = host_file_snapshot_kinds,
        .host_kind_count = sizeof(host_file_snapshot_kinds) / sizeof(host_file_snapshot_kinds[0]),
        .remap = getenv("ELFRUN_SNAPSHOT_REMAP"), .thread = restore_thread};
    int error = kernel_snapshot_restore(&restore, data, (size_t)status.st_size);
    if (!error && !restoring.count) error = kernel_snapshot_fail(restore.message, sizeof(restore.message), -LINUX_EINVAL,
                                                                 "the snapshot has no thread");
    if (!error) {
        worker.cpu = restore.cpu;
        x86_insn_policy_set_cpu(policy, &worker.cpu, &restore.isa);
    }
    if (error) {
        fprintf(stderr, "elfrun-linux: cannot restore %s: %s\n", path, restore.message);
        _exit(EXIT_WORKER_FAILURE);
    }
    kernel_snapshot_restore_release(&restore);
    munmap(data, (size_t)status.st_size);
    close(fd);
    worker.space.brk_start = restore.brk_start;
    worker.space.brk = restore.brk;
    show_cpu();
}

// Starts the restored threads; the first runs on this host thread once it calls run_thread. The
// process table learns their host identities.
static void start_restored_threads(void) {
    worker.main_thread.guest.tid = (uint32_t)gettid();
    worker.live_threads = 1;
    kernel_task_link(&worker.main_thread.task);
    // The process, then its first thread here, which is not the process's own when that one ended.
    kernel_ptable_set_host(processes(), worker.process.pid, getpid(), 0);
    kernel_ptable_set_host(processes(), worker.main_thread.task.tid, getpid(), gettid());
    for (size_t i = 1; i < restoring.count; ++i) {
        int32_t tid = restoring.threads[i]->task.tid;
        int64_t host = start_thread(restoring.threads[i]);
        if (host < 0) fail("cannot start a thread of the snapshot");
        kernel_ptable_set_host(processes(), tid, getpid(), host);
    }
    free(restoring.threads);
    restoring.threads = NULL;
}

// The worker's system call filter (linux/syscall_filter.h), once its setup is done and before the
// runs.
static void install_filter(void) {
    if (linux_syscall_filter_install()) fail("cannot install the system call filter (ELFRUN_UNSAFE_NO_SECCOMP=1 runs without it)");
}

int main(int argc, char **argv) {
    int restore = argc == 3 && !strcmp(argv[1], "--restore");
    if (argc < 2 || (!restore && argv[1][0] == '-' && argv[1][1] == '-')) {
        fprintf(stderr, "usage: elfrun-linux PROGRAM [ARG...]\n       elfrun-linux --restore SNAPSHOT\n");
        return 2;
    }
    linux_trace_set_mask(linux_trace_parse_env(getenv("ELFRUN_TRACE")));
    // Who the guest's first process is (--user), and whether execve honors set-ID bits; a restore
    // takes both from its snapshot instead (kernel_cred_adopt).
    if (kernel_identity_setup(getenv("ELFRUN_USER"), getenv("ELFRUN_ALLOW_SETUID")))
        fail("ELFRUN_USER is not UID or UID:GID");
    // The window lies below every host mapping. It does not under Linux's legacy layout (an
    // unlimited stack rlimit), which maps libraries bottom-up from a third of the address space.
    if (lowest_mapping() < MM_ARENA_END) fail("the worker must be a position-independent executable loaded above the guest arena");
    const char *page_error = guest_abi_check_host_page(&guest_abi_x86_64, (size_t)sysconf(_SC_PAGESIZE));
    if (page_error) fail(page_error);
    worker.process = (KernelProcess){
        .machine = GUEST_X86_64, .abi = &guest_abi_x86_64, .host = &host_system, .memory = &worker.space.memory};
    kernel_locks_init(&worker.process.locks, KERNEL_LOCKS_COARSE);
    linux_memory_init(&worker.space, guest_abi_x86_64.page_size, GUEST_BASE, MM_ARENA_END,
                      &worker.process.locks.mm);
    open_instance();
    worker.main_thread.task = (KernelTask){.process = &worker.process};
    // A restored process has the pid and tids its snapshot recorded (restore_snapshot).
    if (!restore && kernel_process_start(&worker.main_thread.task, getpid(), gettid(), NULL))
        fail("cannot enter the process table");
    inherit_dispositions(&worker.process);
    // The instance's first process publishes its ports, before any fork.
    publish_ports(getenv("ELFRUN_PUBLISH"));
    const char *test_hooks = getenv("ELFRUN_TEST_HOOKS");
    worker.test_hooks = test_hooks && !strcmp(test_hooks, "1");

    // Setting up the process takes no lock: no other thread runs yet, and without a current task
    // (kernel_current) the block hooks have nothing to let go of.
    guest_fd_table_init(&worker.files);
    host_events_init(&worker.files, &kernel_block_hooks);
    configure_egress();
    mount_file_systems();

    LinuxEngineConfig config = {
        .handler = handle_syscall,
        .space = &worker.space,
        .safe_point = safe_point,
        .sent_signal = catch_signal,
    };
    configure_engine(&config, restore);
    GuestVdsoCounter counter = x86_shadow_vdso_counter(&config.insn_policy, NULL, host_keeps_time_on_tsc());
    guest_vdso_clock_setup(&counter);
    if (restore) {
        restore_snapshot(argv[2], &config.insn_policy);
        keep_shared_memory();
        guest_isa = config.insn_policy.isa;
        worker.engine = start_engine(&config);
        start_restored_threads();
        start_control();
        install_filter();
        run_thread(&worker.main_thread, NULL, NULL);
        pthread_exit(NULL);
    }
    install_standard_streams();
    guest_isa = config.insn_policy.isa;
    size_t envc = 0;
    while (environ[envc]) ++envc;
    int error = kernel_exec_open(&worker.kernel_files, argv[1], (size_t)argc - 1, argv + 1, envc, environ,
                                 &current_program.program.exec);
    if (!error) error = kernel_program_prepare(&worker.kernel_files, GUEST_X86_64, &current_program.program);
    if (error) {
        fprintf(stderr, "elfrun-linux: cannot run %s: %s\n", argv[1], strerror(-error));
        _exit(EXIT_WORKER_FAILURE);
    }
    kernel_process_show(&worker.process, &current_program.program.exec);
    LinuxProgram program;
    if ((error = linux_program_install(&worker.space, &current_program, &worker.cpu_aux, &program))) {
        fprintf(stderr, "elfrun-linux: cannot load %s: %s\n", argv[1], strerror(-error));
        _exit(EXIT_WORKER_FAILURE);
    }
    set_process_info();
    worker.engine = start_engine(&config);
    worker.main_thread.guest.tid = (uint32_t)gettid();
    worker.live_threads = 1;
    kernel_task_link(&worker.main_thread.task);
    start_control();
    install_filter();

    run_thread(&worker.main_thread, &program, NULL);
    // The main thread ended and others go on: the process ends with the last of them.
    pthread_exit(NULL);
}

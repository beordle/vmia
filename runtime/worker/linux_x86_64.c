// A Linux x86-64 guest process on a Linux x86-64 host, run by one of the engines of
// host/linux/engine.h.
//
// It is what `vmia run` and `vmia restore` start on this host (instance_run,
// core/instance/launch.h): everything it is told comes in a RunSpec (core/instance/run_spec.h),
// which the command line filled in (cli/command.h). It reads no environment variable.
//
// A name (--name) puts the instance's control channel at STATE_DIR/run/NAME
// (host/posix/control.h), on which it takes commands such as "snapshot"; a snapshot continues in
// another instance with `vmia restore` (see "Snapshots" below).
//
// --insn-policy sets what the engine does with host-revealing instructions
// (x86_insn_policy_parse), for example --insn-policy cpuid=emulate,rdtsc=emulate,rdrand=forbid;
// --cpu names the CPU baseline the guest is shown, for example --cpu x86-64-v2. The engine reads
// both (x86_shadow_configure; configure_engine).
//
// --egress is where the guest's network traffic goes (core/net/egress.h): direct (the
// default), deny, or through a proxy, socks5://[USER[:PASSWORD]@]HOST:PORT or
// http://[USER[:PASSWORD]@]HOST:PORT. The guest's loopback is the instance's
// own (core/net/loopback.h); each -p is a port the host reaches it at:
// [ADDRESS:]HOST_PORT:GUEST_PORT[/tcp|/udp]. --dns is what
// becomes of the guest's DNS queries (core/net/dns.h), for example
// --dns '*.ads.example nxdomain; fake-ip:198.18.0.0/15', or rules:FILE; without it, the egress
// setting's default (kernel_egress_set_dns: through a proxy, fake-ip; otherwise none), and empty,
// none (configure_egress).
//
// --root is the host directory that is the guest's root file system, and may be the host's own
// root. The guest cannot leave it (host/posix/dir_fs.h). /proc, /sys and /dev are the
// kernel's (core/fs/kernfs.h); /dev falls back to the host's devices, such as terminals, and
// /etc/hosts, hostname and resolv.conf are the guest's network identity (core/net/identity.h). With the host's root, the guest starts in the worker's
// working directory, otherwise at "/". A dynamically linked program starts in its interpreter
// (PT_INTERP), loaded from the guest's root.
//
// --upper, a host directory, makes the root an overlay (core/fs/overlayfs.h): the root
// is only read, and what the guest changes goes to the upper directory, which keeps it for later
// runs. A forked child shares it, as it shares every host directory. Each -v is one more host
// directory, at the guest path it names.
//
// A directory's mode says what path resolution may keep of its names (core/fs/dcache.h):
// `cache=trust` (the default for a directory that is not the host's own root: the instance owns
// it, and nothing outside it changes it while it runs), `cache=revalidate` (each name the cache
// knows is checked against the host, by device, inode and change time; the default for the host's
// own root and /dev), `cache=none`, or `immutable`: nothing changes the directory while the
// instance runs, the instance included, so its names, stats and link targets are kept in core
// (core/fs/indexfs.h) and asked of the host once per directory. An immutable root is read-only,
// or the lower layer of the --upper overlay, whose upper layer stays `trust`.
//
// There is no sandbox beyond the root directory (refactor/06-hosts.md): the Linux host runs
// programs its user trusts. Open files are host files
// (host/posix/host_file.h); core/ answers every file system call (core/fd/sys_file.h).
//
// Each guest thread is a host thread, and fork is the host's fork: a child process is a copy of
// this worker. A vfork child runs in its parent's worker until it calls execve or exits
// (start_vfork). execve replaces the guest program in this worker (host/linux/program.h).
//
// Guest pids and tids are the instance's own, from its process table (core/instance/process_table.h),
// which lives in memory the first worker maps shared before any fork: the first process is pid 1,
// whatever the host numbers it. The table knows each one's host pid and tid; core/ routes kill and
// tgkill through it, and the senders' host pids in signals the host delivers are translated back
// (linux_signals_catch). Each worker reaps its own host children (the reaper thread, host/linux/process_table.c),
// so one that a host signal ends leaves a zombie in the table, not a ghost. Before the first guest
// process starts, the worker forks the instance's broker (host/linux/broker.h), which stays what the
// caller started: it is the host's child subreaper, so host orphans come to it and it reports
// them, and it opens one member's descriptors in another (Instance.import_handle). A worker whose
// guest has a shared mapping has a keeper (host/linux/host_process.h): a host process in its address
// space that walks the robust futex lists SIGKILL or a crash of the worker left, which its reaper
// waits for before it reaps (keep_shared_memory).
//
// Signals go through the host (host/linux/signals.h): it ignores the ones the guest ignores, and its
// handler posts the others to the kernel (core/task/sys_signal.h), which carries out default actions
// as they arrive and delivers the rest when a system call ends or at a safe point. The kernel
// kicks the thread that is to take a signal (HostThread.interrupt, LinuxEngine.kick): a host call it
// waits in fails with EINTR, and guest code it runs stops at a safe point (safe_point), so a
// thread computing in a loop takes its signals as promptly as one in a system call. The guest's
// kill and the like go through the process table, whose doorbell wakes the receiver's relay
// (kernel_signal_relay). Faults of guest code are delivered at a safe
// point too (kernel_signal_fault); the engine's host handler for SIGSEGV, SIGBUS, SIGILL, SIGFPE
// and SIGTRAP hands the ones a process sent to linux_signals_catch.
//
// execve in a process with several threads ends the others first, as Linux does: the kernel marks
// them exiting and kicks them, and each ends when it reaches the kernel (kernel_exec_end_threads):
// at a system call (exit_thread) or a safe point (end_thread).

#include "host/posix/record_file.h"
#include "../host/linux/broker.h"
#include "../host/linux/cloudfs.h"
#include "../host/posix/control.h"
#include "../host/posix/detach.h"
#include "../host/linux/syscall_filter.h"
#include "core/instance/control.h"
#if defined(__aarch64__)
#include "arch/aarch64/advsimd.h"
#include "arch/aarch64/cpu_state.h"
#endif
#include "core/instance/launch.h"
#include "core/host_sandbox.h"
#include "core/instance/run_spec.h"
#include "core/util/cache_budget.h"
#include "core/util/debug_options.h"
#include "wasm32_guest.h"
#include "core/instance/window_setting.h"
#include "../host/linux/engine.h"
#include "../host/linux/snapshot_lazy.h"
#include "../host/posix/postcopy_tcp.h"
#include "host/posix/snapshot_session.h"
#include "host/posix/handoff.h"
#include "host/posix/preflight.h"
#include "core/snapshot/http_source.h"
#include "core/snapshot/session_coord.h"
#include "core/event/shared_pipe.h"
#include "core/task/exec_hooks.h"
#include "core/event/waiter.h"
#include "core/event/wake.h"
#include "../engine/shadow/gdb_rsp.h"
#include "../host/linux/host_process.h"
#include "../host/linux/memory.h"
#include "../host/linux/process_table.h"
#include "../host/linux/program.h"
#include "../host/linux/signals.h"
#include "../host/linux/spawn_limit.h"
#include "../host/linux/zygote.h"
#include "../abi/guest_abi.h"
#include "personality/darwin/cfprefsd.h"
#include "personality/darwin/portable_host.h"
#include "personality/darwin/state.h"
#include "personality/darwin/windowserver.h"
#include "personality/darwin/workqueue.h"
#include "personality/darwin/shared.h"
#include "personality/darwin/program.h"
#include "personality/darwin/syscall.h"
#include "host/vulkan/gpu_vk.h"
#include "abi/aarch64/registers.h"
#include "abi/darwin/macho.h"
#if defined(__aarch64__)
#include "../abi/aarch64/context.h"
#include "../arch/aarch64/insn_isa.h"
#define LINUX_GUEST_MACHINE GUEST_AARCH64
#define LINUX_GUEST_ABI worker.arm_abi
#define LINUX_GUEST_SYSCALL linux_aarch64_syscall
#define LINUX_GUEST_PLATFORM "linux/arm64"
#define LINUX_ISA_TRANSLATOR aarch64_isa_translator
#else
#include "../abi/x86_64/context.h"
#include "core/fs/isa_dev.h"
#define LINUX_GUEST_MACHINE GUEST_X86_64
#define LINUX_GUEST_ABI guest_abi_x86_64
#define LINUX_GUEST_SYSCALL linux_x86_64_syscall
#define LINUX_GUEST_PLATFORM "linux/amd64"
#define LINUX_ISA_TRANSLATOR x86_isa_translator
#endif
#include "worker/cross_elf.h"
#include "worker/linux_cross_engine.h"
#include "../core/abi_wire.h"
#include "core/task/clock.h"
#include "core/event/epoll.h"
#include "host/posix/errno_map.h"
#include "host/posix/host_net_offline.h"
#include "core/tty/pty.h"
#include "host/posix/pty_bridge.h"
#include "core/task/exec_record.h"
#include "core/task/execve.h"
#include "core/fd/fasync.h"
#include "../core/fs/indexfs.h"
#include "core/fs/mount_plan.h"
#include "../core/fs/imagefs.h"
#include "../core/fs/indexfs.h"
#include "core/event/futex.h"
#include "../core/guest.h"
#include "core/audio/dsp.h"
#include "core/gpu/virtgpu.h"
#include "../core/host.h"
#include "host/linux/audio_alsa.h"
#include "display/gui_linux.h"
#include "host/linux/gles_egl.h"
#include "core/instance/instance.h"
#include "core/task/image.h"
#include "core/mm/mm.h"
#include "../core/net/dns.h"
#include "../core/net/egress.h"
#include "core/snapshot/preflight.h"
#include "core/snapshot/snapshot.h"
#include "core/net/socket.h"
#include "core/fd/sys_file.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_process.h"
#include "core/task/sys_task.h"
#include "core/task/seccomp.h"
#include "core/task/sys_signal.h"
#include "core/task/vfork.h"
#include "core/task/guest_thread.h"
#include "core/task/inprocess.h"
#include "core/task/task.h"
#include "core/task/timer.h"
#include "abi/x86_64/user_desc.h"
#include "core/task/vdso.h"
#include "../core/fs/builtin.h"
#include "../host/posix/dir_fs.h"
#include "../host/posix/host_events.h"
#include "../host/posix/host_file.h"
#include "../host/posix/host_net_broker.h"
#include "host/linux/leak_check.h"
#include "host/posix/usage.h"

#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <fcntl.h>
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
#include <sys/prctl.h>
#include <sys/auxv.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

enum {
    STACK_BYTES = 8 << 20,
    DISPATCH_STACK_BYTES = 1 << 20, // where engine code and the kernel layer run, per thread
    HOST_THREAD_STACK_BYTES = DISPATCH_STACK_BYTES + (256 << 10),
    EXIT_WORKER_FAILURE = 125,
};
// The guest's window is [GUEST_BASE, GuestAbi.task_size), Linux's user address space. Below MM_ARENA_END
// it is the guest's alone: core/mm/mm.h's arena, where the guest's memory goes unless it names an
// address, and below it room for fixed-address programs and MAP_FIXED. Above, the worker's own
// memory lies too, and the guest gets what it names an address for where the worker has none
// (MmSpace.shared_low): 64-bit Wine, for one, puts its DLLs below 0x700000000000.
// The layout is core's, the same on every run and every host: the stack, the program and every
// mapping land at the same addresses, so a run can be reproduced, and a snapshot can be restored
// on another host. The worker itself lies above the
// arena: Linux loads a PIE at two thirds of the 47-bit space (0x555555554000 and up, wherever
// ASLR puts it) with its brk heap right after it, and its libraries, thread stacks and other
// mappings higher still, top-down from below the stack.
static const uint64_t GUEST_BASE = 0x10000; // the usual vm.mmap_min_addr

// A guest thread and the host thread that runs it. `guest` is first: the engines know only it;
// the kernel knows only `task`.
typedef struct WorkerThread {
    LinuxGuestThread guest;
    KernelTask task;
    jmp_buf exit; // where the host thread goes when the guest thread ends (run_thread)
    // On WorkerProcess.ending from the moment its task leaves the process's list (exit_thread) until
    // its host thread has let go of it (run_thread), all under the process's locks.
    struct WorkerThread *next_ending;
    int ending;
    // A thread of a restored snapshot: its registers, as the snapshot recorded them, until it
    // starts (LinuxEngine.restore). NULL otherwise.
    unsigned char *restored;
    size_t restored_size;
    uint64_t restored_gs; // and its GS base
    // The first thread of a guest process this host process started for another's fork or a vfork
    // child's execve (refactor/22-single-process.md, section 15): it tells the process table its
    // host thread, and starts `start` when it is set (start_child).
    int first_of_process;
    const LinuxProgram *start;
    LinuxProgram start_program;
    // An x86-64 process's thread that ran AArch64 code (isa_run, refactor/60-native-bridge.md): its
    // AArch64 executor, a LinuxCrossThread, from its first VMIA_ISA_RUN to its end. NULL otherwise.
    LinuxCrossThread *isa;
    // Its execve started a program of another engine (change_engine): the registers of its call's end.
    int engine_changed;
    _Alignas(16) uint64_t exec_regs[CROSS_CONTEXT_WORDS];
    void *dispatch_top; // the stack it was attached with (LinuxEngine.attach)
} WorkerThread;

static WorkerThread *task_thread(KernelTask *task) {
    return (WorkerThread *)((char *)task - offsetof(WorkerThread, task));
}

struct WorkerVfork;

typedef struct LinuxSnapshotMapping {
    struct LinuxSnapshotMapping *next;
    KernelObjectId object;
    char path[];
} LinuxSnapshotMapping;

typedef struct {
    uint64_t start;
    uint64_t size;
    uint64_t offset;
    ShadowFileIdentity file;
} LinuxRestoredCodeFile;

// One guest process the worker runs, and what is its own: its kernel process, its memory, its
// descriptors and file state, its threads, its part in the host's signals. Everything else of the
// worker (`worker`, below) is the instance's, which all of its guest processes share. A worker
// runs one guest process, which main makes, and a guest fork is a host fork: each host process has
// its own, a vfork child aside, which runs in its parent's (WorkerVfork). Code that runs for a task
// finds it from the task's process (worker_process); nothing else names it.
typedef struct WorkerProcess {
    KernelProcess process;
    LinuxAddressSpace space;
    PosixSnapshotFileSource lazy_file;
    SnapshotHttpSource lazy_http;
    SnapshotSequentialPrefetch lazy_prefetch_state;
    SnapshotPrefetchPolicy lazy_prefetch;
    SnapshotSource lazy_source;
    LinuxSnapshotLazyHost lazy_host;
    SnapshotLazyOps lazy_ops;
    SnapshotLazy lazy;
    int lazy_fd;
    int lazy_is_http;
    LinuxEngineSpace *engine; // what the engine made of the code in `space` (LinuxEngine.open)
    // With --isa aarch64, in an x86-64 process: what the AArch64 executors of its threads share of
    // `space` (a LinuxCrossSpace), told of the space's changes beside the engine (isa_open). NULL otherwise.
    LinuxCrossSpace *isa;
    GuestFdTable files;
    KernelFiles kernel_files;
    // Its sockets, over its descriptors and file state (KernelProcess.files, .sockets); a vfork
    // child has its own copies (core/task/vfork.h).
    GuestSockets sockets;
    LinuxSignals signals;
    WorkerThread main_thread;
    unsigned live_threads; // the process ends when the last one does
    // The threads whose guest thread ended and whose host thread is letting go of them: a fork
    // (which holds the same locks) finds each either on the process's list or here.
    WorkerThread *ending;
    // The vfork children running on its threads, changed and read under the locks of
    // KSYS_LOCK_ALL (which clone, execve and the exit of a vfork child take): a host fork copies
    // their descriptor tables with the rest of the process, and the new process lets go of those
    // that are not its own (become_child_process). Otherwise their references would keep the host
    // files open there: another thread's O_CLOEXEC pipe, which its parent waits to see closed.
    struct WorkerVfork *running_vforks;
    // The program prepared, once it replaced the old one: valid until it starts.
    LinuxPreparedProgram current_program;
    // The control thread's task (start_control): not one of the process's threads, but it holds
    // the process's locks as one would while it stops them and writes the snapshot. The FIFO it
    // reads.
    KernelTask control_task;
    int control;
    int restored_peer; // a restored session peer never answers the instance's named control channel
    // The threads of the process being restored, the first to run on the main host thread.
    struct {
        WorkerThread **threads;
        size_t count;
    } restoring;
    // Its last thread ended, and the process ends alone (ends_alone): with `exit_code` as that
    // thread's exit call gave it, unless an end with a status was asked for (kernel_process_ending).
    int ended;
    int exit_code;
    LinuxSnapshotMapping *snapshot_mappings; // shared mappings of host files by object id
    struct {
        LinuxRestoredCodeFile *items;
        size_t count;
        size_t cap;
    } restored_code_files;
} WorkerProcess;

// The guest process whose memory `process` runs in: its own, or a vfork child's parent's, which the
// child shares (core/task/vfork.h). The control and watch threads' tasks are its process's.
static WorkerProcess *worker_process(const KernelProcess *process) {
    return (WorkerProcess *)((char *)process->memory - offsetof(WorkerProcess, space.memory));
}

static struct {
    const LinuxEngine *engine;
    LinuxEngineConfig engine_config; // what it was started with, as another one would be (change_engine)
#if defined(__aarch64__)
    GuestAbi arm_abi;
#else
    // --isa aarch64 (refactor/60-native-bridge.md): what /dev/vmia-isa says of the AArch64 code this
    // worker runs on the threads of its x86-64 processes (Instance.isa), and the CPU that code is shown.
    KernelIsa isa;
    GuestCpuModel isa_cpu;
#endif
    KernelMountTable mounts; // the guest's mount table, core's (core/fs/mount_plan.h)
    KernelLocalInstance instance; // its process table is in memory every worker of the instance maps
    KernelEgressConfig egress; // where guest network traffic goes (instance.instance.egress)
    const RunSpec *spec; // what the instance was started with
    // What this worker opened of the guest's root: a host directory (`root`, and what the guest sees
    // of an immutable one) or a rootfs pack (`pack`, mapped at `pack_bytes`, as `image`), and
    // --upper's directory.
    DirFs root;
    KernelIndexFs root_index;
    int pack;
    char pack_hash[65];
    void *pack_bytes;
    size_t pack_size;
    SnapshotHttpImageFs http_image;
    KernelImageFs image;
    DirFs upper;
    KernelHostfs root_host, upper_host; // the two as the guest sees them (core/fs/hostfs.h)
    // -v: one host directory each, and what the guest sees of an immutable one.
    struct WorkerVolume {
        DirFs directory;
        KernelHostfs host;
        KernelIndexFs index;
        LinuxCloudfs *cloudfs; // a cloudfs= mount's, in place of `directory`; NULL for the others
    } *volumes;
    DirFs devices; // the host's /dev, below the kernel's devices
    KernelMount host_devices;
    HostSerialConfig serial; // --serial: the host's ports the guest has as its own (open_serial)
    GuestCpuModel cpu; // what the guest is shown of its CPU (configure_engine)
    GuestCpuAux cpu_aux;
    char cpu_features[1024];
    LinuxInstanceControl control; // --name, and who is at it, until the broker has them (take_name)
    int test_hooks;        // --debug test-hooks: the test-only operation (HostTask.test_handle) answers
    int attach_kick;       // --debug attach-kick: each guest thread is kicked once attached (run_on_dispatch_stack)
    WorkerProcess *restoring_process; // active target during kernel_snapshot_restore for mapped_file_handle
    // The host's controlling terminal as the table knows it (kernel_terminal_inherit), whose
    // signals reach only its guest foreground group (linux_signals_catch); 0 when the guest does not have it.
    uint32_t host_terminal;
    // The host's part of the process table (host/linux/process_table.h), and of the host's signals
    // (host/linux/signals.h).
    LinuxProcessHost process_host;
    LinuxSignalsHost signals;
    // --debug window and window-fork (core/instance/window_setting.h): the guest windows' kind
    // (WINDOW_SETTING_NONE: none), a linear one's size, a chunked one's arena and chunk size. With a
    // window, a fork or a vfork child's execve makes a guest process in this host process (`multi`),
    // each in a window of its own, all of them in `set` (refactor/22-single-process.md, section 15).
    WindowSetting window;
    int multi;
    KernelInprocess inprocess_storage;
    KernelInprocess *inprocess; // &inprocess_storage with `multi`, else NULL
    LinuxGui *gui;
    KernelSnapshotDeviceInbox dev_inbox;
    // The snapshot file `vmia restore` names, opened before the worker enters its sandbox
    // (enter_linux_sandbox), which grants paths the guest's files are in and not this one: the
    // worker holds the file, not access to its path. -1 when the snapshot is not a local file.
    int restore_fd;
    int restore_errno; // why opening it failed, for restore_snapshot to say
} worker = {.restore_fd = -1};

static KernelProcessTable *processes(void) { return &worker.instance.processes; }

// The instance ends before it ran anything, or its first process does: says so, also to who waits at its name when
// this process is the one that answers there (until the broker does).
static _Noreturn void end_start(ControlEndReason reason, const char *what, const char *message) {
    fprintf(stderr, "vmia: %s%s%s\n", what, *what ? ": " : "", message);
    linux_instance_control_opened(&worker.control);
    posix_control_release(&worker.control.name);
    linux_instance_control_tell(&worker.control, &(ControlEnd){reason, EXIT_WORKER_FAILURE, message});
    _exit(EXIT_WORKER_FAILURE);
}

static _Noreturn void fail(const char *message) { end_start(CONTROL_ENDED_NOT_STARTED, "", message); }

// As fail, for a setting that is wrong: `what` names it as the user wrote it.
static _Noreturn void fail_setting(const char *what, const char *message) {
    end_start(CONTROL_ENDED_NOT_STARTED, what, message);
}

// The process's locks are core's, in fine mode as the Windows x64 worker's (core/event/kernel_lock.h):
// each system call takes those of its class, a safe point and the end of a thread theirs, and a
// call lets go of them while it blocks in the host (kernel_block_hooks, kernel_block_begin). The
// address space's lock (KernelLocks.mm) is what host/linux/memory.h's changes are made under.

// Guest sockets are host sockets (core/net/socket.h); those on the guest's own addresses are the
// instance's loopback network (core/net/loopback.h). AF_UNIX sockets are the instance's own, in
// its shared memory (core/net/unix_socket.h), named in the guest's mounts (WorkerProcess.sockets).

// A vfork child (core/task/vfork.h) runs on the thread that called vfork, as a process of its own
// (KernelVforkChild: its KernelProcess, descriptor table and file state), until it calls execve or
// exits; the WorkerProcess's own (process, files, kernel_files) stay the parent's, whose other
// threads go on meanwhile.
typedef struct WorkerVfork {
    KernelVforkChild child; // first: what core/task/vfork.h hands back is this
    // The parent thread's own, which it gets back (finish_vfork).
    uint64_t guest_fs;
    uint64_t clear_child_tid;
    pid_t thread; // the host thread it runs on
    struct WorkerVfork *next_running;
} WorkerVfork;

static WorkerVfork *vfork_child(KernelProcess *process) { return (WorkerVfork *)kernel_vfork_child(process); }

// The descriptors of the process `task` runs for (KernelProcess.files: a vfork child's own).
// The task's descriptors: a thread made without CLONE_FILES has a table of its own, and so does
// a process its fork made (core/task/sys_task.h, kernel_task_files), as Linux's files_struct is the
// task's.
static GuestFdTable *files_of(const KernelTask *task) { return kernel_task_files(task)->table; }

static int64_t host_result(int64_t result) { return result < 0 ? -(int64_t)errno : result; }

static int writable(const GuestMemory *memory, uint64_t address, size_t size) {
    return guest_memory_piece_prefix(memory, (GuestAddress){address}, size, GUEST_WRITE) == size;
}

// getrusage: the host's numbers for this worker, which is the guest process (its translation
// included) or the calling thread. Core supplies the CPU time consumed by guest waits.
// The host is x86-64 Linux, so its struct rusage is the guest's.
// KernelHostUsage: the host's own (the worker is the guest's process), but for the children, whose
// CPU times core counts as it reaps them (the host's would include the processes the worker made
// for itself).
static int usage(KernelTask *task, int who, KernelRusage *out) {
    int error = host_process_usage(who, out);
    if (!error && who == KERNEL_RUSAGE_CHILDREN) {
        int64_t times[4];
        kernel_children_usage(task->process, times);
        out->utime = (KernelTimeval){times[0], times[1]};
        out->stime = (KernelTimeval){times[2], times[3]};
    }
    return error;
}

// The keeper (host/linux/host_process.h) of a process that has a shared mapping, before the guest can
// put a robust futex there.
// With every guest process in this host process (`multi`) there is none: nothing outlives the host
// process to wait on a robust futex it left (refactor/13-broker.md, section 13.2).
static void keep_shared_memory(WorkerProcess *self) {
    if (!worker.multi && linux_memory_shared(&self->space)) linux_keeper_start(&self->process);
}

static int64_t map_memfd(void *context, const uint64_t args[6], const MmSource *source) {
    return linux_memory_map(context, args, source);
}

static ShadowFileIdentity file_identity(const KernelStat *status) {
    return (ShadowFileIdentity){.dev = status->dev, .ino = status->ino, .size = (uint64_t)status->size,
                                .mtime_sec = status->mtime.sec, .mtime_nsec = status->mtime.nsec,
                                .ctime_sec = status->ctime.sec, .ctime_nsec = status->ctime.nsec};
}

// A private mapping of host file `host` at `address` (mmap's `args`): when it is executable and not
// writable, and the file was settled as it was mapped (core/task/image.h, kernel_file_settled), the
// engine may share its translations with the instance's other processes that map the same file
// there (engine/shadow/x86_64.h, x86_shadow_mapped_file). Called with the memory locked for writing,
// as mmap made the change. The identity is the file's now: a write(2) into the file later changes the
// mapping's bytes but not its identity, and processes that adopt translations of it then may run
// what another process translated from the bytes before (x86_64.h, X86FileIdentity).
static int mapped_code_identity(const GuestFdResource *host, ShadowFileIdentity *out) {
    if (!host || !host->ops || !host->ops->stat) return 0;
    struct timespec now;
    KernelStat status;
    if (clock_gettime(CLOCK_REALTIME, &now) || host->ops->stat(host->metadata, &status)) return 0;
    int64_t tick = host->ops->time_granularity ? host->ops->time_granularity(host->metadata) : -1;
    if (!kernel_file_settled(&status, (int64_t)now.tv_sec * 1000000000 + now.tv_nsec, tick)) return 0;
    *out = file_identity(&status);
    return 1;
}

static void mapped_code(WorkerProcess *self, const GuestFdResource *host, uint64_t address, const uint64_t args[6]) {
    if ((args[2] & (PROT_EXEC | PROT_WRITE)) != PROT_EXEC) return;
    if (!worker.engine || !worker.engine->mapped_file) return;
    ShadowFileIdentity file;
    if (!mapped_code_identity(host, &file)) return;
    uint64_t mask = self->space.memory.page_size - 1;
    worker.engine->mapped_file(self->engine, address, (args[1] + mask) & ~mask, args[5], &file);
}

static void free_snapshot_mappings(WorkerProcess *self) {
    while (self->snapshot_mappings) {
        LinuxSnapshotMapping *next = self->snapshot_mappings->next;
        free(self->snapshot_mappings);
        self->snapshot_mappings = next;
    }
}

static void remember_snapshot_mapping(WorkerProcess *self, const GuestFdResource *file, KernelObjectId object) {
    if (!self || !kernel_object_valid(object) || !self->space.memory.objects) return;
    LinuxSnapshotMapping **entry = &self->snapshot_mappings;
    while (*entry) {
        LinuxSnapshotMapping *mapping = *entry;
        if (kernel_object_same(mapping->object, object)) return;
        if (!kernel_object_live(self->space.memory.objects, mapping->object)) {
            *entry = mapping->next;
            free(mapping);
        } else {
            entry = &mapping->next;
        }
    }
    char path[KERNEL_PATH_MAX];
    if (kernel_files_describe_file(&self->kernel_files, file, path, sizeof(path))) return;
    size_t length = strlen(path) + 1;
    LinuxSnapshotMapping *mapping = malloc(sizeof(*mapping) + length);
    if (!mapping) return;
    *mapping = (LinuxSnapshotMapping){.next = self->snapshot_mappings, .object = object};
    memcpy(mapping->path, path, length);
    self->snapshot_mappings = mapping;
}

// mmap of open file `file` (args[4], its descriptor, unused here).
static int64_t map_open_file(WorkerProcess *self, const GuestFdResource *file, const uint64_t given[6],
                             GuestMapping mapping) {
    MmFileMap call = {&self->space, map_memfd, mapping};
    // The object's offset may be another than the file's (KernelFileOps.memory_object).
    uint64_t args[6] = {given[0], given[1], given[2], given[3], given[4], given[5]};
    if (file->ops && file->ops->mmap) return file->ops->mmap(file->metadata, args, mm_map_backing, &call);
    if (kernel_tmpfs_is_memfd(file) || kernel_tmpfs_is_shm_object(file))
        return kernel_tmpfs_object_map(file, args, mm_map_backing, &call);
    // A file of a rootfs pack (core/fs/imagefs.h): its bytes, which never change, are copied.
    const void *bytes;
    size_t size;
    if (!kernel_imagefs_contents(file, &bytes, &size)) {
        MmSource copy = {.host_file = -1, .contents = bytes, .length = size};
        return mm_map_backing(&call, args, &copy);
    }
    if (kernel_imagefs_is_file(file)) {
        unsigned char *slice = NULL;
        size_t slice_len = 0;
        int err = kernel_imagefs_read_slice(file, args[5], (size_t)args[1], &slice, &slice_len);
        if (err) return err;
        uint64_t zero_off[6] = {args[0], args[1], args[2], args[3], args[4], 0};
        MmSource copy = {.host_file = -1, .contents = slice, .length = slice_len};
        int64_t res = mm_map_backing(&call, zero_off, &copy);
        free(slice);
        return res;
    }
    // The host file holds the pages (a FUSE passthrough open's is its backing file).
    const GuestFdResource *host = guest_resource_host_file(file);
    MmSource source = {.host_file = host_file_fd(host)};
    int shared = (args[3] & MAP_TYPE) != MAP_PRIVATE, host_backed = source.host_file >= 0;
    KernelStat status;
    // A file whose bytes are a memory object (a tmpfs file) maps the object: a memfd.
    if (source.host_file < 0 && file->ops && file->ops->memory_object) {
        int64_t handle;
        uint64_t end = args[5] > UINT64_MAX - args[1] ? UINT64_MAX : args[5] + args[1];
        uint64_t capacity, identity;
        int error = file->ops->memory_object(file->metadata, end, &args[5], &handle, &capacity, &identity);
        if (error) return error;
        source.host_file = handle;
        source.object = kernel_object_tmpfs_key(identity);
    } else if (source.host_file >= 0 && shared && host->ops->stat && !host->ops->stat(host->metadata, &status)) {
        int acc = fcntl((int)source.host_file, F_GETFL);
        if (acc >= 0 && (acc & O_ACCMODE) == O_RDONLY) {
            if (args[2] & PROT_WRITE) return -LINUX_EACCES;
            source.shared_no_write = 1;
        } else {
            source.writable = 1;
        }
        source.object = kernel_object_host_file_key(&status);
    }
    if (source.host_file < 0) return -LINUX_ENODEV;
    int error = host_backed ? host_file_prepare_mapping(host, source.writable) : 0;
    if (error) return error;
    int64_t address = mm_map_backing(&call, args, &source);
    if (address >= 0 && !shared && host_backed) mapped_code(self, host, (uint64_t)address, args);
    if (address >= 0 && shared && host_backed && self->space.memory.objects)
        remember_snapshot_mapping(self, file, kernel_object_lookup(self->space.memory.objects, &source.object));
    return address;
}

static int64_t map(WorkerProcess *self, GuestFdTable *table, const uint64_t args[6]) {
    int64_t result;
    if (args[3] & MAP_ANONYMOUS) result = linux_memory_map(&self->space, args, NULL);
    else {
        GuestFileDescription *file = guest_fd_acquire(table, (int)(uint32_t)args[4]);
        if (!file) return -LINUX_EBADF;
        result = map_open_file(self, guest_file_resource(file), args, mm_file_mapping(file, args[5]));
        guest_file_release(file);
    }
    if (result >= 0 && (args[3] & MAP_TYPE) != MAP_PRIVATE) keep_shared_memory(self);
    return result;
}

static int64_t linux_map_shared_object(const MmSource *source, uint64_t offset, uint64_t size, unsigned protection) {
    KernelTask *task = kernel_current;
    if (!task || !source) return -LINUX_EINVAL;
    WorkerProcess *self = worker_process(task->process);
    MmFileMap call = {&self->space, map_memfd, (GuestMapping){0}};
    uint64_t args[6] = {0, size, protection, MAP_SHARED, UINT64_MAX, offset};
    unsigned held = kernel_lock_widen(task, KSYS_LOCK_MM_WRITE);
    int64_t mapped = mm_map_backing(&call, args, source);
    kernel_lock_narrow(task, held);
    return mapped;
}

static int linux_darwin_remap_shared(const GuestMemory *memory, uint64_t target, uint64_t source, uint64_t size,
                                     uint32_t *maximum) {
    if (!memory || size == 0) return 0;
    void *dst_ptr = guest_memory_data(memory, target);
    void *src_ptr = guest_memory_data(memory, source);
    if (!dst_ptr || !src_ptr) return DARWIN_KERN_NO_SPACE;

    // 1. If source is backed by a live kernel shared memory object (e.g. mach_make_memory_entry
    //    or IOSurface memfd), fetch a fresh host fd from the instance broker and MAP_SHARED|MAP_FIXED
    //    the exact same backing onto target so both aliases share physical pages (never caching raw fds).
    KernelTask *task = kernel_current;
    Instance *instance = (task && task->process) ? task->process->instance : NULL;
    size_t ridx = 0;
    if (instance && instance->fetch_handle && memory->objects && mm_find_region(memory, source, &ridx)) {
        const GuestRegion *reg = guest_region_at(memory, ridx);
        KernelObjectKey key;
        if (reg && source >= reg->start.value && size <= reg->size - (source - reg->start.value) &&
            !kernel_object_key(memory->objects, reg->object, &key) &&
            (key.kind == KERNEL_OBJECT_BACKED_MEMORY || key.kind == KERNEL_OBJECT_BACKED_SURFACE)) {
            int64_t handle = -1;
            if (!instance->fetch_handle(instance, (int64_t)key.key[0], 0, &handle) && handle >= 0) {
                uint64_t foff = reg->offset + (source - reg->start.value);
                struct stat st;
                int ok = (fstat((int)handle, &st) == 0 && (uint64_t)st.st_size >= foff + size);
                void *r = ok ? mmap(dst_ptr, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED,
                                    (int)handle, (off_t)foff)
                             : MAP_FAILED;
                close((int)handle);
                if (r != MAP_FAILED) {
                    if (maximum) *maximum = 7u; // READ|WRITE|EXEC
                    return 0;
                }
            }
        }
    }

    // 2. Otherwise promote anonymous source+target onto a fresh shared memfd so both aliases stay coherent.
    int fd = (int)syscall(SYS_memfd_create, "vmia-remap", 1u /* MFD_CLOEXEC */);
    if (fd >= 0 && ftruncate(fd, (off_t)size) == 0) {
        void *tmp = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (tmp != MAP_FAILED) {
            memcpy(tmp, src_ptr, (size_t)size);
            munmap(tmp, (size_t)size);
            void *r1 = mmap(src_ptr, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0);
            void *r2 = mmap(dst_ptr, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0);
            close(fd);
            if (r1 != MAP_FAILED && r2 != MAP_FAILED) {
                if (maximum) *maximum = 7u;
                return 0;
            }
        } else {
            close(fd);
        }
    } else if (fd >= 0) {
        close(fd);
    }
    return DARWIN_KERN_NO_SPACE;
}

static int64_t start_thread(WorkerThread *child);

// `parent` is a guest thread, or what the relay calls core as (linux_darwin_relay): the new thread's
// engine state is then made after one of the process's threads.
static int linux_darwin_thread_start_locked(KernelTask *parent, const DarwinThreadStart *start,
                                            const DarwinAbiThread *darwin_thread) {
    KernelTask *from = NULL;
    for (KernelTask *t = parent->process->tasks; t; t = t->next_task) {
        if (!task_thread(t)->guest.engine_state) continue;
        if (t == parent) {
            from = t;
            break;
        }
        if (!from) from = t;
    }
    if (!from) return -LINUX_EAGAIN;
    WorkerThread *child = calloc(1, sizeof(*child));
    if (!child) return -LINUX_ENOMEM;
    child->guest.guest_fs = start->tls;
    kernel_task_clone(&child->task, parent, 1);
    int files_error = kernel_task_clone_files(&child->task, parent, KERNEL_CLONE_FILES | KERNEL_CLONE_FS);
    if (!files_error) files_error = kernel_darwin_thread_attach(&child->task, darwin_thread);
    if (files_error) {
        kernel_task_release(&child->task);
        free(child);
        return files_error;
    }
    int32_t tid = kernel_ptable_add_thread(processes(), parent->process->pid, 0, 0);
    if (tid < 0) {
        kernel_task_release(&child->task);
        free(child);
        return tid;
    }
    int cred_error = kernel_ptable_set_cred(processes(), tid, kernel_task_cred(&child->task));
    if (cred_error) {
        kernel_ptable_remove_thread(processes(), tid);
        kernel_task_release(&child->task);
        free(child);
        return cred_error;
    }
    kernel_task_set_tid(&child->task, tid);
    child->guest.task = &child->task;
    int error = worker.engine->clone(&task_thread(from)->guest, &child->guest, start->sp);
    if (error) {
        kernel_ptable_remove_thread(processes(), tid);
        kernel_task_release(&child->task);
        free(child);
        return error;
    }
#if defined(__aarch64__)
    GuestContext regs = {.sp = start->sp, .pc = start->pc};
    memcpy(regs.x, start->registers, sizeof(start->registers));
    linux_shadow_aarch64_load_context(&child->guest, &regs, start->tls);
#else
    linux_cross_engine_darwin_start(&child->guest, start);
#endif
    int64_t started = start_thread(child);
    if (started < 0) {
        kernel_ptable_remove_thread(processes(), tid);
        return (int)started;
    }
    return 0;
}

static int linux_darwin_thread_start(KernelTask *parent, const DarwinThreadStart *start,
                                     const DarwinAbiThread *darwin_thread) {
    if (!parent || !start) return -LINUX_EINVAL;
    // The threads' list and count are the SIGNAL class's, as for clone_thread.
    unsigned held = kernel_lock_widen(parent, KSYS_LOCK_SIGNAL);
    int error = linux_darwin_thread_start_locked(parent, start, darwin_thread);
    kernel_lock_narrow(parent, held);
    return error;
}

static int linux_darwin_thread_rendezvous(KernelTask *caller) {
    if (!caller || !caller->process) return DARWIN_KERN_SUCCESS;
    kernel_lock_acquire(caller, KSYS_LOCK_SIGNAL);
    for (KernelTask *t = caller->process->tasks; t; t = t->next_task) {
        if (t == caller || t->exiting) continue;
        WorkerThread *wt = (WorkerThread *)((char *)t - offsetof(WorkerThread, task));
        worker.engine->kick(&wt->guest);
    }
    kernel_lock_release(caller);
    sched_yield();
    return DARWIN_KERN_SUCCESS;
}

static int64_t exec_program(KernelTask *task, const uint64_t args[6]);

static int64_t linux_darwin_spawn(KernelTask *caller, const DarwinSpawnRequest *request) {
    if (!caller || !request) return -LINUX_EINVAL;
    if (request->set_exec) {
        int error = kernel_darwin_spawn_apply(caller, request);
        if (!error) error = (int)exec_program(caller, request->exec);
        kernel_lock_release(caller);
        return error;
    }
    int outcome[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, outcome)) return -errno;
    kernel_lock_acquire(caller, KSYS_LOCK_ALL);
    int64_t pid = kernel_clone_guest(caller, (KernelCloneArgs){.flags = 17 /* SIGCHLD */}, KERNEL_TASK_PROCESS);
    if (!pid) {
        kernel_lock_release(caller);
        close(outcome[0]);
        int error = kernel_darwin_spawn_apply(caller, request);
        if (!error) error = (int)exec_program(caller, request->exec);
        kernel_lock_release(caller);
        ssize_t written;
        do { written = send(outcome[1], &error, sizeof(error), MSG_NOSIGNAL); }
        while (written < 0 && errno == EINTR);
        close(outcome[1]);
        if (error || written != sizeof(error)) _exit(126);
        return 0;
    }
    kernel_lock_release(caller);
    close(outcome[1]);
    int error = 0;
    ssize_t received = 0;
    if (pid > 0) {
        do { received = recv(outcome[0], &error, sizeof(error), MSG_WAITALL); }
        while (received < 0 && errno == EINTR);
    }
    close(outcome[0]);
    if (pid < 0) return pid;
    if (received == sizeof(error) && !error) return pid;
    const uint64_t wait_args[6] = {(uint64_t)pid, 0, 0, 0, 0, 0};
    kernel_wait4(caller, wait_args);
    kernel_lock_release(caller);
    return received == sizeof(error) ? error : -LINUX_EIO;
}

static void linux_copy_file_simple(const char *src, const char *dst, mode_t mode) {
    int in = open(src, O_RDONLY | O_CLOEXEC);
    if (in < 0) return;
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (out < 0) { close(in); return; }
    char buf[16384];
    ssize_t n;
    while ((n = read(in, buf, sizeof(buf))) > 0) {
        ssize_t w = 0;
        while (w < n) {
            ssize_t r = write(out, buf + w, (size_t)(n - w));
            if (r <= 0) { close(in); close(out); return; }
            w += r;
        }
    }
    close(in);
    close(out);
}

static void linux_mkdir_p(const char *path, mode_t mode) {
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof(tmp), "%s", path) >= (int)sizeof(tmp)) return;
    for (char *p = tmp + 1; *p; ++p) {
        if (*p == '/') {
            *p = '\0';
            (void)mkdir(tmp, mode);
            *p = '/';
        }
    }
    (void)mkdir(tmp, mode);
}

// Auto-stage VMIACompositor.dylib & VMIAMetal.bundle beside the vmia binary into
// spec->upper so Darwin GUI apps run with zero manual cp / DYLD_INSERT_LIBRARIES boilerplate.
static int linux_stage_darwin_gui_plugins(const RunSpec *spec) {
    if (!spec || !spec->upper || !spec->upper[0]) return 0;
    int want_gui = spec->gui != 0;
    int want_metal = want_gui || debug_option("darwin-virtual-frame") != NULL || debug_option("darwin-gpu") != NULL;
    if (!want_gui && !want_metal) return 0;
    char exe[PATH_MAX];
    ssize_t elen = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (elen <= 0) return 0;
    exe[elen] = '\0';
    char *slash = strrchr(exe, '/');
    if (!slash) return 0;
    *slash = '\0';

    int staged_comp = 0;
    char src[PATH_MAX], dst_dir[PATH_MAX], dst[PATH_MAX];
    if (want_gui &&
        snprintf(src, sizeof(src), "%s/VMIACompositor.dylib", exe) < (int)sizeof(src) &&
        access(src, R_OK) == 0 &&
        snprintf(dst_dir, sizeof(dst_dir), "%s/run/vmia", spec->upper) < (int)sizeof(dst_dir) &&
        snprintf(dst, sizeof(dst), "%s/VMIACompositor.dylib", dst_dir) < (int)sizeof(dst)) {
        linux_mkdir_p(dst_dir, 0755);
        linux_copy_file_simple(src, dst, 0755);
        staged_comp = 1;
    }

    const char *gpu_opt = debug_option("darwin-gpu");
    if (want_metal && (!gpu_opt || strcmp(gpu_opt, "soft") != 0) &&
        snprintf(src, sizeof(src), "%s/VMIAMetal.bundle/Contents/MacOS/VMIAMetal", exe) < (int)sizeof(src) &&
        access(src, R_OK) == 0 &&
        snprintf(dst_dir, sizeof(dst_dir), "%s/System/Library/Extensions/VMIAMetal.bundle/Contents/MacOS", spec->upper) < (int)sizeof(dst_dir) &&
        snprintf(dst, sizeof(dst), "%s/VMIAMetal", dst_dir) < (int)sizeof(dst)) {
        linux_mkdir_p(dst_dir, 0755);
        linux_copy_file_simple(src, dst, 0755);
        if (snprintf(src, sizeof(src), "%s/VMIAMetal.bundle/Contents/Info.plist", exe) < (int)sizeof(src) &&
            snprintf(dst, sizeof(dst), "%s/System/Library/Extensions/VMIAMetal.bundle/Contents/Info.plist", spec->upper) < (int)sizeof(dst)) {
            linux_copy_file_simple(src, dst, 0644);
        }
    }
    return staged_comp;
}

static int linux_darwin_service_trace_enabled(void) {
    return debug_option("darwin-service-trace") != NULL;
}

static void linux_darwin_trace_stderr(const char *s, size_t n) {
    if (s && n) (void)write(STDERR_FILENO, s, n);
}

typedef struct {
    uint32_t magic;
    _Atomic uint32_t seq;
    uint32_t width;
    uint32_t height;
} DarwinDisplayShmHeader;

static void linux_darwin_scanout_present(const uint8_t *bgra, uint32_t width, uint32_t height, uint32_t bpr) {
    static uint8_t *shm_map = NULL;
    static size_t shm_size = 0;
    static uint32_t shm_w = 0, shm_h = 0, shm_seq = 0;
    if (!bgra || !width || !height || !worker.spec || !worker.spec->state_dir || !worker.spec->gui) return;
    size_t need = sizeof(DarwinDisplayShmHeader) + (size_t)width * (size_t)height * 4u;
    if (!shm_map || shm_w != width || shm_h != height || shm_size < need) {
        if (shm_map) { munmap(shm_map, shm_size); shm_map = NULL; shm_size = 0; }
        char path[PATH_MAX];
        if (snprintf(path, sizeof(path), "%s/display.rgba", worker.spec->state_dir) >= (int)sizeof(path)) return;
        int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (fd < 0) return;
        if (ftruncate(fd, (off_t)need) != 0) { close(fd); return; }
        void *p = mmap(NULL, need, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        close(fd);
        if (p == MAP_FAILED) return;
        shm_map = (uint8_t *)p;
        shm_size = need;
        shm_w = width;
        shm_h = height;
        DarwinDisplayShmHeader *hdr = (DarwinDisplayShmHeader *)shm_map;
        hdr->magic = 0x564D4941u;
        hdr->width = width;
        hdr->height = height;
        atomic_store_explicit(&hdr->seq, shm_seq, memory_order_release);
    }
    uint8_t *dst = shm_map + sizeof(DarwinDisplayShmHeader);
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t *srow = bgra + (size_t)y * bpr;
        uint8_t *drow = dst + (size_t)y * (size_t)width * 4u;
        for (uint32_t x = 0; x < width; ++x) {
            drow[x * 4u + 0u] = srow[x * 4u + 2u];
            drow[x * 4u + 1u] = srow[x * 4u + 1u];
            drow[x * 4u + 2u] = srow[x * 4u + 0u];
            drow[x * 4u + 3u] = 0xffu;
        }
    }
    DarwinDisplayShmHeader *hdr = (DarwinDisplayShmHeader *)shm_map;
    atomic_store_explicit(&hdr->seq, ++shm_seq, memory_order_release);
}

static int linux_darwin_scanout_present_gpu(const void *pixels_va, uint32_t width, uint32_t height) {
    if (!pixels_va || !width || !height || !worker.spec || !worker.spec->state_dir || !worker.spec->gui) return 0;
    return kernel_gpu_vulkan_present_ahb(pixels_va, width, height, worker.spec->state_dir);
}

static const DarwinHost *linux_darwin_host(void) {
    static DarwinHost resolved;
    static int ready = 0;
    if (!ready) {
        DarwinHost overrides = {
            .spawn = linux_darwin_spawn,
            .map_shared_object = linux_map_shared_object,
            .remap_shared = linux_darwin_remap_shared,
            .thread_start = linux_darwin_thread_start,
            .thread_rendezvous = linux_darwin_thread_rendezvous,
            .service_trace_enabled = linux_darwin_service_trace_enabled,
            .trace_stderr = linux_darwin_trace_stderr,
            .scanout_present = linux_darwin_scanout_present,
            .scanout_present_gpu = linux_darwin_scanout_present_gpu,
        };
        const char *air_opt = debug_option("darwin-air");
        if (air_opt) {
            if (strcmp(air_opt, "c") == 0) kernel_gpu_vulkan_set_air_mode(1);
            else if (strcmp(air_opt, "llvm") == 0) kernel_gpu_vulkan_set_air_mode(2);
            else kernel_gpu_vulkan_set_air_mode(0);
        }
        const char *gtrace_opt = debug_option("darwin-gpu-trace");
        if (gtrace_opt) kernel_gpu_vulkan_set_trace(strcmp(gtrace_opt, "perf") == 0 ? -1 : atoi(gtrace_opt));
        const char *gpu_opt = debug_option("darwin-gpu");
        if (!gpu_opt || strcmp(gpu_opt, "auto") == 0 || strcmp(gpu_opt, "vulkan") == 0) {
#ifdef __ANDROID__
            // Defer dlopen("libvulkan.so") until a process actually opens IOAccelVMIA:
            // Android Vulkan drivers initialize libbinder ProcessState, which aborts after fork().
            overrides.gpu_backend = &kernel_gpu_vulkan_backend;
#else
            const KernelGpuBackend *vk = kernel_gpu_vulkan_backend_probe();
            if (vk) overrides.gpu_backend = vk;
#endif
        }
        kernel_darwin_host_with_defaults(&overrides, &resolved);
        ready = 1;
    }
    return &resolved;
}

typedef struct {
    int active;
    int platform_exec;
    int identity_verified;
    uint32_t build_platform;
    uint32_t release_policy;
    uint8_t has_cdhash;
    uint8_t cdhash[20];
    char identity[128];
    char team_id[32];
    void *der_ent;
    uint32_t der_size;
    void *xml_ent;
    uint32_t xml_size;
    uint8_t uuid[16];
    int storage_folders;
    int signer_verified;
    uint8_t signer[SHA256_DIGEST_BYTES];
} LinuxDarwinExecInfo;

static void linux_capture_darwin_exec(LinuxDarwinExecInfo *info, KernelProgram *prog) {
    memset(info, 0, sizeof(*info));
    KernelDarwinProgram *darwin = prog ? kernel_darwin_program(prog) : NULL;
    if (!darwin) return;
    kernel_program_verify_darwin_signer_cached(prog, &worker.instance.instance);
    const DarwinExecutable *sig = &darwin->executable;
    const char *p = prog->exec.program;
    int is_sys_path = p && (strncmp(p, "/System/", 8) == 0 || strncmp(p, "/usr/", 5) == 0 ||
                            strncmp(p, "/bin/", 5) == 0 || strncmp(p, "/sbin/", 6) == 0);
    if (sig->has_cdhash && (darwin->identity_verified || is_sys_path))
        darwin->platform_exec = 1;
    info->active = 1;
    info->platform_exec = darwin->platform_exec;
    info->identity_verified = darwin->identity_verified || darwin->platform_exec;
    info->build_platform = sig->build_platform;
    info->release_policy = prog->exec.release_policy;
    info->storage_folders = darwin->storage_folders;
    info->signer_verified = darwin->signer_verified;
    memcpy(info->signer, darwin->signer, sizeof(info->signer));
    memcpy(info->uuid, sig->uuid, sizeof(info->uuid));
    info->has_cdhash = sig->has_cdhash;
    if (sig->has_cdhash) memcpy(info->cdhash, sig->cdhash, sizeof(info->cdhash));
    snprintf(info->identity, sizeof(info->identity), "%s", sig->identity);
    snprintf(info->team_id, sizeof(info->team_id), "%s", sig->team_id);
    if (info->platform_exec && prog->exec.contents.data) {
        size_t total = prog->exec.contents.size;
        if (sig->der_entitlements_size > 0 &&
            sig->der_entitlements_offset <= total &&
            sig->der_entitlements_size <= total - sig->der_entitlements_offset) {
            info->der_ent = malloc(sig->der_entitlements_size);
            if (info->der_ent) {
                memcpy(info->der_ent, prog->exec.contents.data + sig->der_entitlements_offset,
                       sig->der_entitlements_size);
                info->der_size = sig->der_entitlements_size;
            }
        }
        if (sig->xml_entitlements_size > 0 &&
            sig->xml_entitlements_offset <= total &&
            sig->xml_entitlements_size <= total - sig->xml_entitlements_offset) {
            info->xml_ent = malloc(sig->xml_entitlements_size);
            if (info->xml_ent) {
                memcpy(info->xml_ent, prog->exec.contents.data + sig->xml_entitlements_offset,
                       sig->xml_entitlements_size);
                info->xml_size = sig->xml_entitlements_size;
            }
        }
    }
}

static void linux_drop_darwin_exec(LinuxDarwinExecInfo *info) {
    free(info->der_ent);
    free(info->xml_ent);
    memset(info, 0, sizeof(*info));
}

static void linux_apply_darwin_exec(KernelProcess *process, LinuxDarwinExecInfo *info) {
    if (!info) return;
    if (info->active) {
        DarwinAbiState *state = kernel_darwin_state(process);
        memcpy(state->executable_uuid, info->uuid, sizeof(state->executable_uuid));
        memcpy(state->executable_signer, info->signer, sizeof(state->executable_signer));
        state->executable_signer_verified = info->signer_verified;
        state->storage_folders = info->storage_folders;
        kernel_ptable_finish_darwin_exec(
            kernel_cred_table(process), process->pid, info->release_policy,
            info->der_ent, info->der_size, info->xml_ent, info->xml_size,
            info->has_cdhash ? info->cdhash : NULL,
            info->identity[0] ? info->identity : NULL,
            info->team_id[0] ? info->team_id : NULL,
            info->identity_verified, info->build_platform);
        if (info->platform_exec)
            kernel_darwin_set_platform_code(process, DARWIN_PLATFORM_CODE_VERIFIED);
        kernel_ptable_darwin_responsibility_on_exec(kernel_cred_table(process), process->pid, 0);
    }
    linux_drop_darwin_exec(info);
}

// /dev/console (KernelDevFs.write_console), which a Darwin guest's daemons log to: vmia's stderr.
static int64_t write_console(const void *buffer, size_t length) {
    ssize_t written = write(STDERR_FILENO, buffer, length);
    return written < 0 ? -errno : (int64_t)written;
}

// The program now in `process`, when it is a Darwin one: `first` when it is the instance's,
// before which launchd's processes start.
static void linux_activate_program(KernelProcess *process, KernelTask *task, const LinuxProgram *program,
                                   const KernelExec *exec, LinuxDarwinExecInfo *info, int first) {
    if (!program->darwin_macho) { // the instance runs Linux's: kernel_program_admit
        linux_drop_darwin_exec(info);
        return;
    }
    if (kernel_darwin_active(process)) {
        kernel_darwin_kevent_proc_reset(process);
        kernel_darwin_workqueue_proc_reset(process);
    }
    const int error = kernel_darwin_activate_process(process, task, linux_darwin_host(),
                                                     exec->envp, exec->envc, first ? processes() : NULL,
                                                     first ? &worker.instance.wake : NULL, first);
    if (error) { // the program before it is gone: there is none to go back to
        fprintf(stderr, "vmia: cannot start a Darwin program: %s\n", strerror(-error));
        _exit(EXIT_WORKER_FAILURE);
    }
    linux_apply_darwin_exec(process, info);
    // The wake relay sleeps without a timeout until the program is Darwin's (linux_darwin_service):
    // ring our doorbell so that Mach polling starts.
    kernel_wake_ring_self(&worker.instance.wake);
    worker.mounts.vfs.dev.write_console = write_console; // it stays: a descriptor of the device may be open
    if (debug_option("darwin-virtual-frame"))
        kernel_darwin_windowserver_set_dump_path(debug_option("darwin-virtual-frame"));
    if (debug_option("darwin-virtual-events"))
        kernel_darwin_windowserver_script_events(debug_option("darwin-virtual-events"));
}

// The relay's part in a Darwin process: what moves without a call of the guest's, as the Darwin
// hosts' relay does it (host/darwin/fixed_native.c). It runs while the gate is open; exec, a
// snapshot and the like close it first (linux_darwin_quiesce) and wait for a pass that runs.
static struct {
    _Atomic int closed, running;
} darwin_relay;

static __attribute__((noinline)) void linux_darwin_relay(KernelProcess *process) {
    if (!kernel_darwin_state(process)->abi_lock_ready ||
        atomic_load_explicit(&process->freezing, memory_order_acquire)) return;
    atomic_fetch_add(&darwin_relay.running, 1);
    if (!atomic_load(&darwin_relay.closed) && kernel_darwin_needs_mach_poll(process)) {
        kernel_darwin_abi_lock(process);
        if (process->tasks) {
            KernelTask holder;
            DarwinAbiThread holder_state;
            kernel_darwin_relay_task(&holder, &holder_state, process);
            kernel_current = &holder;
            kernel_darwin_poll_mach(&holder, linux_darwin_host());
            KernelProcessTable *pt = kernel_cred_table(process);
            uint64_t wseq = pt ? kernel_ptable_watch_seq(pt) + 1 : 0;
            kernel_darwin_kevent_proc_ready(process);
            kernel_darwin_workqueue_proc_ready(&holder, linux_darwin_host());
            if (wseq) __atomic_store_n(&kernel_darwin_state(process)->last_proc_watch_seq, wseq, __ATOMIC_RELAXED);
            kernel_current = NULL;
        }
        kernel_darwin_abi_unlock(process);
    }
    atomic_fetch_sub(&darwin_relay.running, 1);
}

// Closes the gate (`closed`), when the relay's pass is over, or opens it. A pass may wait for the
// kernel locks `task` holds, which are let go of meanwhile.
static void linux_darwin_quiesce(KernelTask *task, int closed) {
    atomic_store(&darwin_relay.closed, closed);
    if (!closed || !atomic_load(&darwin_relay.running)) return;
    unsigned held = task ? task->locks_held : 0;
    if (held) kernel_lock_release(task);
    while (atomic_load(&darwin_relay.running)) sched_yield();
    if (held) kernel_lock_acquire(task, held);
}

static void linux_darwin_receive(void *context) {
    KernelProcess *process = context;
    kernel_signal_relay(process);
    if (kernel_darwin_active(process)) linux_darwin_relay(process);
}

// Host descriptors' readiness, and a Darwin process's events, which no doorbell announces: looked for
// each millisecond, whatever the pass before this found, for another process's message may come at
// any time. A pass with nothing to do reads a few words (kernel_darwin_needs_mach_poll).
static int linux_darwin_service(void *context) {
    KernelProcess *process = context;
    int next_ms = kernel_host_ready_sample(&worker.instance.host_ready);
    if (!kernel_darwin_active(process)) return next_ms;
    // Mach messages wake the target immediately via kernel_wake_channel_notify/ring_pid;
    // the timer is only a fallback for HID/proc/remote-map sweeps.
    int poll_ms = kernel_darwin_needs_mach_poll(process) ? 10 : 100;
    return next_ms >= 0 && next_ms < poll_ms ? next_ms : poll_ms;
}

// Where a Darwin program's memory goes, in an address space that holds none yet. macOS's arm64
// MACH_VM_MAX_ADDRESS is 0x70_0000_0000 (39 bits), and SwiftUI and AttributeGraph pack an enum's
// spare bits above bit 38: the arena is [32 GiB, 40 GiB). Darwin arm64 also reserves [0, 4 GiB)
// as __PAGEZERO (Swift ABI LEAST_VALID_POINTER = 0x1_0000_0000 uses addresses < 4 GiB as enum
// extra-inhabitant tags), so in guest-window mode (e.g. 39-bit VA Android) keep arena_low >= 4 GiB.
static void darwin_arena(LinuxAddressSpace *space, const KernelProgram *program) {
    if (!kernel_darwin_program(program)) return;
    if (guest_window_active(&space->window.view)) {
        if (space->arena_low < UINT64_C(0x100000000)) space->arena_low = UINT64_C(0x100000000);
        return;
    }
    // Place the Darwin executable/shared-cache/stack arena above xzone_malloc's
    // 16..63 GiB (0x0400000000..0x1000000000) guard reservation range while staying
    // strictly below IR_DIRECT_BITS (39 bits = 512 GiB = 0x8000000000).
    space->arena_low = UINT64_C(0x3000000000);
    space->arena_end = UINT64_C(0x3800000000);
    space->high = UINT64_C(0x7000000000);
}

// HostMem.map_file: shmat's mapping of a System V segment's file.
static int64_t map_file(KernelTask *task, const GuestFdResource *file, const uint64_t args[6]) {
    WorkerProcess *self = worker_process(task->process);
    int64_t result = map_open_file(self, file, args, (GuestMapping){0});
    if (result >= 0 && (args[3] & MAP_TYPE) != MAP_PRIVATE) keep_shared_memory(self);
    return result;
}


#if !defined(__aarch64__)
// Whether the host kernel keeps its clocks on the TSC: it found the TSC synchronized between CPUs
// and steady, so the vDSO's clocks may read it too (x86_shadow_vdso_counter).
static int host_keeps_time_on_tsc(void) {
    char source[16] = {0};
    int fd = open("/sys/devices/system/clocksource/clocksource0/current_clocksource", O_RDONLY | O_CLOEXEC);
    ssize_t count = fd < 0 ? -1 : read(fd, source, sizeof(source) - 1);
    if (fd >= 0) close(fd);
    return count >= 3 && !strcmp(source, "tsc\n");
}
#endif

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

// Where a guest pointer the host is handed points on the host (core/guest.h: in a guest window, the
// window's base + the address); NULL stays NULL. An address the guest has not mapped is one the host
// has not either, and the call fails with EFAULT as Linux's would.
static uint64_t host_pointer(const GuestMemory *memory, uint64_t guest) {
    return guest ? (uint64_t)(uintptr_t)guest_memory_data(memory, guest) : 0;
}

// The arguments of a call the host makes for the guest, with each of `pointers` (a bit for each
// argument) at its host address in `memory`.
static void host_arguments(const GuestMemory *memory, const uint64_t args[6], unsigned pointers, uint64_t out[6]) {
    for (unsigned i = 0; i < 6; ++i) out[i] = pointers >> i & 1u ? host_pointer(memory, args[i]) : args[i];
}

static int64_t blocking_pointers(KernelTask *task, long number, const uint64_t args[6], unsigned pointers) {
    uint64_t host_args[6];
    host_arguments(task->process->memory, args, pointers, host_args);
    return blocking_syscall(task, number, host_args);
}

// The same for a call whose args[slot] points to an absolute time of `clock`: the host waits for
// the time its own clock tells, which a restored guest's monotonic clocks are ahead of or behind
// (core/task/clock.h).
static int64_t blocking_until(KernelTask *task, long number, const uint64_t args[6], unsigned pointers, int slot,
                              uint32_t clock) {
    struct timespec at;
    if (!args[slot] || !kernel_clock_is_monotonic(clock) || !kernel_clock_offset_ns())
        return blocking_pointers(task, number, args, pointers);
    // The time is read from guest memory here, which a futex's class does not hold
    // (core/syscall_table.c).
    kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
    if (guest_copy_in(task->process->memory, args[slot], &at, sizeof(at))) return -LINUX_EFAULT;
    if (at.tv_nsec < 0 || at.tv_nsec >= 1000000000) return -LINUX_EINVAL;
    int64_t host = kernel_clock_to_host(clock, (int64_t)at.tv_sec * 1000000000 + at.tv_nsec);
    if (host < 0) host = 0;
    at = (struct timespec){.tv_sec = host / 1000000000, .tv_nsec = host % 1000000000};
    uint64_t host_args[6];
    host_arguments(task->process->memory, args, pointers, host_args);
    host_args[slot] = (uint64_t)(uintptr_t)&at;
    return blocking_syscall(task, number, host_args);
}

// futex: the host's own, under no lock of the process (core/syscall_table.c); the waits whose
// timeout is an absolute time of CLOCK_MONOTONIC as blocking_until says. A wake or a requeue does
// not sleep, so no signal ends it: with EINTR the guest would take a wake that was not made for done.
static int64_t futex(KernelTask *task, const uint64_t args[6]) {
    enum {
        WAIT = 0, REQUEUE = 3, CMP_REQUEUE = 4, WAKE_OP = 5, LOCK_PI = 6, WAIT_BITSET = 9, WAIT_REQUEUE_PI = 11,
        CMP_REQUEUE_PI = 12, LOCK_PI2 = 13, COMMAND = 127, CLOCK_REALTIME_FLAG = 256,
    };
    unsigned command = (unsigned)args[1] & COMMAND;
    // The word, the timeout of a wait (else a count) and the second word of a requeue or a WAKE_OP.
    unsigned pointers = 1u;
    if (command == WAIT || command == LOCK_PI || command == WAIT_BITSET || command == WAIT_REQUEUE_PI ||
        command == LOCK_PI2)
        pointers |= 1u << 3;
    if (command == REQUEUE || command == CMP_REQUEUE || command == WAKE_OP || command == WAIT_REQUEUE_PI ||
        command == CMP_REQUEUE_PI)
        pointers |= 1u << 4;
    if (command != WAIT && command != LOCK_PI && command != WAIT_BITSET && command != WAIT_REQUEUE_PI && command != LOCK_PI2) {
        uint64_t host_args[6];
        host_arguments(task->process->memory, args, pointers, host_args);
        long result = syscall(SYS_futex, host_args[0], host_args[1], host_args[2], host_args[3], host_args[4], host_args[5]);
        return result < 0 ? -errno : result;
    }
    int absolute = command == WAIT_BITSET || command == WAIT_REQUEUE_PI || command == LOCK_PI2;
    if (!absolute || (args[1] & CLOCK_REALTIME_FLAG)) return blocking_pointers(task, SYS_futex, args, pointers);
    return blocking_until(task, SYS_futex, args, pointers, 3, KERNEL_CLOCK_MONOTONIC);
}

// FUTEX_WAIT_BITSET with `flags` on the word at `address`, until `deadline` (NULL: none), an absolute
// time of the guest's monotonic clock, or with FUTEX_CLOCK_REALTIME of the host's realtime one.
static int64_t host_futex_wait(KernelTask *task, const GuestMemory *memory, uint64_t address, uint32_t expected,
                               const KernelTimespec *deadline, int flags) {
    struct timespec at;
    if (deadline) {
        int64_t ns = deadline->sec * 1000000000 + deadline->nsec;
        if (!(flags & FUTEX_CLOCK_REALTIME) && (ns = kernel_clock_to_host(KERNEL_CLOCK_MONOTONIC, ns)) < 0) ns = 0;
        at = (struct timespec){.tv_sec = ns / 1000000000, .tv_nsec = ns % 1000000000};
    }
    const uint64_t args[6] = {(uint64_t)(uintptr_t)guest_memory_data(memory, address),
                              (uint64_t)(FUTEX_WAIT_BITSET | flags), expected,
                              deadline ? (uint64_t)(uintptr_t)&at : 0, 0, FUTEX_BITSET_MATCH_ANY};
    return blocking_syscall(task, SYS_futex, args);
}

static int64_t futex_wait_until(KernelTask *task, uint64_t address, uint32_t expected, const KernelTimespec *deadline) {
    return host_futex_wait(task, task->process->memory, address, expected, deadline, FUTEX_PRIVATE_FLAG);
}

static int64_t futex_wake_private(KernelTask *task, uint64_t address, int count) {
    if (address & 3) return -LINUX_EINVAL;
    const GuestMemory *memory = task->process->memory;
    kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
    int ok = guest_memory_prefix(memory, (GuestAddress){address}, sizeof(uint32_t), GUEST_READ) == sizeof(uint32_t);
    long woken = ok ? syscall(SYS_futex, guest_memory_data(memory, address), FUTEX_WAKE_PRIVATE, count, NULL, NULL, 0)
                    : -1;
    int err = ok ? (woken < 0 ? -errno : 0) : -LINUX_EFAULT;
    kernel_lock_release(task);
    return err ? err : woken;
}

// The words of PI futexes and robust lists (core/event/futex.h, KernelFutexWords) are host futexes:
// core/ reads and writes them as guest tids, and its waiters sleep in the host kernel on the
// shared key, which every process that maps the word reaches (a process-shared mutex). A wait
// ends for a signal or a kick as any blocking call does.
static int host_word_wait(KernelFutexWords *words, KernelTask *task, const GuestMemory *memory, uint64_t address,
                          uint32_t expected, const KernelTimespec *deadline, int realtime) {
    (void)words;
    int64_t result = host_futex_wait(task, memory, address, expected, deadline, realtime ? FUTEX_CLOCK_REALTIME : 0);
    return result == -LINUX_ETIMEDOUT || result == -LINUX_EINTR ? (int)result : 0;
}

// Wakes waiters on either key: libc waits on a robust mutex with the shared one (glibc) or, for
// one that is not process-shared, the private one (musl). A plain system call: the robust lists
// of a process that a signal ends are walked in its signal handler.
static int host_word_wake(KernelFutexWords *words, const GuestMemory *memory, uint64_t address, int count) {
    (void)words;
    uint32_t *word = guest_memory_data(memory, address);
    long shared = syscall(SYS_futex, word, FUTEX_WAKE, count, NULL, NULL, 0);
    long private = syscall(SYS_futex, word, FUTEX_WAKE_PRIVATE, count, NULL, NULL, 0);
    return (int)((shared > 0 ? shared : 0) + (private > 0 ? private : 0));
}

static KernelFutexWords host_words = {.wait = host_word_wait, .wake = host_word_wake, .interruptible = 1};


// ---- The process table (core/instance/process_table.h) -------------------------------------------

static int ends_alone(const WorkerProcess *self);
static int open_window(WorkerProcess *self);
static int end_alone_signal(KernelProcess *process, int signal);
static const KernelThreadHost thread_host;
static int64_t fork_inprocess(KernelTask *task, const KernelCloneArgs *request, int32_t pid);
static int64_t exec_inprocess(KernelTask *task, LinuxPreparedProgram *prepared);
static void end_alone_process(struct WorkerProcess *self);
static WorkerProcess *make_process(void);
static void program_installed(WorkerProcess *self, const LinuxProgram *start);
static const KernelInprocessOps inprocess_ops;
static void set_process_info(WorkerProcess *self);

// linux_process_fork for guest process `pid`, which `task` forks.
static pid_t fork_child(KernelTask *task, int32_t pid, uint64_t flags) {
    // The instance's holders of the files the child inherits count it first:
    // those of the process the task runs for, which is a vfork child's when one becomes a process,
    // and the task's own when it has them (kernel_task_fork_prepare_files); and the holders of the
    // objects its memory maps (core/instance/object.h).
    KernelFiles *files = task->process->files;
    const GuestMemory *memory = task->process->memory;
    int prepared = kernel_task_fork_prepare_files(task, pid, 0);
    if (!prepared && (prepared = kernel_objects_fork(memory, pid, 0))) kernel_task_fork_prepare_files(task, pid, 1);
    if (prepared < 0) {
        errno = -prepared == LINUX_ENFILE ? ENFILE : ENOMEM;
        return -1;
    }
    pid_t host = linux_process_fork(&worker.process_host, files, task, pid, flags);
    if (host < 0) {
        int error = errno;
        kernel_task_fork_prepare_files(task, pid, 1);
        kernel_objects_fork(memory, pid, 1);
        errno = error;
    }
    return host;
}

// The zygote's fork (host/linux/zygote.h) of `context`, the WorkerProcess: a worker for guest
// process `pid`, whose files the requester prepared (kernel_exec_record_start).
static pid_t zygote_fork(void *context, int32_t pid) {
    WorkerProcess *self = context;
    return linux_process_fork(&worker.process_host, NULL, &self->main_thread.task, pid, 0);
}

// Instance.open_handle (FUSE passthrough, a host file received in SCM_RIGHTS): a descriptor is a
// host file as it is; its own status flags say how it reads and writes, so `kflags` adds nothing.
static int open_handle(Instance *instance, int64_t handle, uint64_t kflags, GuestFdResource *out) {
    (void)instance;
    (void)kflags;
    return host_file_open((int)handle, NULL, &kernel_block_hooks, out);
}

// The signals other processes send `process` wait in the process table; the doorbell's relay takes
// them (kernel_signal_relay) from now on, and once now for what came before.
static void receive_signals(KernelProcess *process) {
    // Several guest processes: the relay hands each its own (core/task/process_set.h).
    if (worker.multi) kernel_wake_set_receiver(&worker.instance.wake, kernel_process_set_relay, &worker.inprocess_storage.set);
    else {
        kernel_wake_set_service(&worker.instance.wake, &worker.instance.instance.events->host_requests,
                                linux_darwin_service, process);
        kernel_wake_set_receiver(&worker.instance.wake, linux_darwin_receive, process);
    }
}

// The instance: its process table and loopback network, in memory that the broker and every
// worker share, which the broker formats before it forks this process, its first; and the
// worker's and `self`'s part in it. A sparse memfd:
// its pages are taken (and charged, under strict overcommit) only as they are written, where shared
// anonymous memory is charged whole as it is mapped; most of it (the tables sized for the most an
// instance may hold, the engine's shared translations) a run never touches.
static void authorize_serial_ports(const RunSpec *spec);
static const char *translation_cache(const RunSpec *spec, char *out, size_t size);

// RLIMIT_NOFILE as this process had it from its caller, before the broker raises its own (a
// native child inherits its parent's): what the instance's processes start with, at most what a
// descriptor table holds (fs.nr_open).
static void caller_nofile(uint64_t out[2]) {
    struct rlimit files;
    out[0] = GUEST_FD_DEFAULT_SOFT;
    out[1] = GUEST_FD_DEFAULT_HARD;
    if (getrlimit(RLIMIT_NOFILE, &files)) return;
    out[1] = files.rlim_max == RLIM_INFINITY || files.rlim_max > GUEST_FD_LIMIT ? GUEST_FD_LIMIT : files.rlim_max;
    out[0] = files.rlim_cur == RLIM_INFINITY || files.rlim_cur > out[1] ? out[1] : files.rlim_cur;
}

// The template that the snapshot being restored has of the cloudfs volume at `guest`: a new session's
// first contents. `identity` is what KernelFsOps.snapshot recorded. Ends the instance when there is none.
static void cloudfs_template(const RunSpec *spec, const char *guest, char *identity, size_t capacity) {
    char message[KERNEL_PATH_MAX + 128];
    SnapshotSource source;
    PosixSnapshotFileSource file;
    if (worker.restore_fd < 0 || posix_snapshot_source_file_init(&source, &file, worker.restore_fd)) {
        snprintf(message, sizeof(message), "cannot read the snapshot %s, which has the first contents of %s", spec->restore, guest);
        fail(message);
    }
    SnapshotInventory *inventory = snapshot_inventory(&source);
    if (!inventory) {
        snprintf(message, sizeof(message), "%s is no snapshot this vmia can read", spec->restore);
        fail(message);
    }
    const SnapshotMount *mount = NULL;
    for (unsigned i = 0; i < inventory->count && !mount; ++i)
        if (!strcmp(inventory->mounts[i].prefix, guest) && !strcmp(inventory->mounts[i].fs.kind, "cloudfs"))
            mount = &inventory->mounts[i];
    if (!mount || strlen(mount->fs.identity) >= capacity) {
        snprintf(message, sizeof(message), "the snapshot is of no instance with a cloudfs= volume at %s", guest);
        fail_setting("-v", message);
    }
    strcpy(identity, mount->fs.identity);
    snapshot_inventory_free(inventory);
}

// Opens the sessions of the cloudfs= mounts, before the broker's process and the guest's part.
static void open_cloudfs(const RunSpec *spec) {
    int answering = 0; // at the instance's name, as this may take long
    worker.volumes = spec->mount_count ? calloc(spec->mount_count, sizeof(*worker.volumes)) : NULL;
    if (spec->mount_count && !worker.volumes) fail("cannot allocate the mounts");
    for (size_t i = 0; i < spec->mount_count; ++i) {
        if (!spec->mounts[i].cloudfs) continue;
        // Its commits are made in the broker's process, which a window's instance does not have.
        if (worker.multi) fail_setting("-v", "cloudfs= does not go with --debug window");
        if (!answering++ && linux_instance_control_opening(&worker.control)) fail("cannot start a thread");
        char message[PATH_MAX + 128];
        int taken_over;
        char base[sizeof(((KernelFsSnapshot *)0)->identity)];
        if (spec->restore) cloudfs_template(spec, spec->mounts[i].guest, base, sizeof(base));
        worker.volumes[i].cloudfs = linux_cloudfs_open(spec->mounts[i].host, spec->mounts[i].guest, spec->mounts[i].cloudfs,
                                                       spec->restore ? base : NULL, &taken_over, message, sizeof(message));
        if (!worker.volumes[i].cloudfs) end_start(taken_over ? CONTROL_ENDED_TAKEN_OVER : CONTROL_ENDED_NOT_STARTED, "-v", message);
    }
    linux_instance_control_opened(&worker.control);
}

// The host directory of mount `index` that the instance's processes work in.
static const char *mount_directory(size_t index) {
    const LinuxCloudfs *volume = worker.volumes[index].cloudfs;
    return volume ? linux_cloudfs_directory(volume) : worker.spec->mounts[index].host;
}

static void open_instance(WorkerProcess *self) {
    uint64_t nofile[2];
    caller_nofile(nofile);
    KernelRecording *recording = NULL;
    if (worker.spec->record) {
        int output;
        if (record_file_create(worker.spec->record, worker.spec->record_full, worker.spec->record_tid, &output))
            fail("cannot create instance recording");
        recording = record_file_map(output);
        close(output);
        if (!recording) fail("cannot map instance recording");
    }
    int fd = (int)syscall(SYS_memfd_create, "vmia-instance", 1u /* MFD_CLOEXEC */);
    if (fd < 0 || ftruncate(fd, (off_t)KERNEL_DARWIN_INSTANCE_BYTES)) fail("cannot make the process table");
    KernelInstanceShared *shared = mmap(NULL, KERNEL_DARWIN_INSTANCE_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (shared == MAP_FAILED) fail("cannot make the process table");
    // Every guest process in this host process (`multi`): the broker is a thread of it, and this
    // process formats the instance (refactor/13-broker.md, section 13). Otherwise the broker is a
    // host process of its own, which formats it before it forks this one.
    authorize_serial_ports(worker.spec);
    // The broker's, which names the files there (host/linux/broker.h, linux_broker_cache).
    char kept[KERNEL_PATH_MAX];
    const char *budget = debug_option("translation-cache-limit");
    linux_broker_set_translation_cache(translation_cache(worker.spec, kept, sizeof(kept)),
                                       budget ? strtoull(budget, NULL, 0) : 0);
    if (!worker.multi) {
        const RunSpec *spec = worker.spec;
        linux_broker_set_serials(&worker.serial);
        if (spec->root.host && *spec->root.host)
            linux_broker_add_mount(spec->root.host, spec->root.read_only || spec->root.immutable ||
                                                        spec->upper != NULL || spec->root_kind == RUN_ROOT_PACK);
        if (spec->upper && *spec->upper) linux_broker_add_mount(spec->upper, 0);
        for (size_t i = 0; i < spec->mount_count; ++i)
            linux_broker_add_mount(mount_directory(i), spec->mounts[i].read_only || spec->mounts[i].immutable);
        linux_broker_start(shared, &linux_process_table_host, (char *)worker.spec->egress,
                           &worker.control);
    }
    worker.process_host =
        (LinuxProcessHost){.instance = &worker.instance.instance, .blocking_syscall = blocking_syscall};
    if (kernel_local_instance_init(&worker.instance, shared, worker.multi, &linux_process_table_host,
                                   kernel_wake_host(), &worker.process_host))
        fail("cannot open the process table");
    if (worker.multi) {
        kernel_darwin_instance_add(&worker.instance);
        const char *jb = debug_option("darwin-jetsam-budget");
        if (jb) {
            int val = atoi(jb);
            kernel_ptable_darwin_set_jetsam_budget(&worker.instance.processes, val > 0 ? (uint32_t)val : 0u);
        }
    } else kernel_darwin_instance_attach(&worker.instance);
    // Allow Darwin guests to register HOST_NOTIFY_CALENDAR_{CHANGE,SET} watches on Linux
    // instead of failing with KERN_NOT_SUPPORTED + immediate MACH_NOTIFY_SEND_ONCE spin-loops.
    if (kernel_darwin_shared(&worker.instance.instance))
        atomic_store(&kernel_darwin_shared(&worker.instance.instance)->host_ports.calendar_mask, 3u);
    kernel_ptable_set_nofile(processes(), nofile[0], nofile[1]);
    worker.instance.instance.record = recording;
    processes()->lock_host = getpid();
    kernel_host_ready_set_poll(&worker.instance.host_ready, host_events_poll_ready);
    kernel_host_ready_set_poll_many(&worker.instance.host_ready, host_events_poll_ready_many);
    if (worker.multi) {
        linux_broker_start_inprocess(&worker.instance.instance, worker.spec->egress, linux_signals_stop_host);
    } else {
        worker.instance.instance.import_handle = linux_broker_import;
        worker.instance.instance.hold_handle = linux_broker_hold;
        worker.instance.instance.fetch_handle = linux_broker_fetch;
        worker.instance.instance.release_handle = linux_broker_release;
        worker.instance.instance.pin_socket = linux_broker_pin_socket;
        worker.instance.instance.export_socket = linux_broker_export_socket;
        worker.instance.instance.fetch_socket = linux_broker_fetch_socket;
        worker.instance.instance.dial = linux_broker_dial;
        worker.instance.instance.reap_sockets = linux_broker_reap_sockets;
    }
    worker.instance.instance.open_handle = open_handle;
    self->process.instance = &worker.instance.instance;
    self->process.futex_words = &host_words;
    // Shared mappings are of the instance's objects (core/instance/object.h); their futexes are the host's.
    self->space.memory.objects = worker.instance.instance.objects;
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
    // Guest threads spawned from the wake relay (e.g. Darwin workqueue workers) inherit
    // the relay's all-blocked signal mask; unblock LINUX_KICK_SIGNAL so kicks, signals,
    // and snapshot freezes can always interrupt this thread.
    sigset_t unblock;
    sigemptyset(&unblock);
    sigaddset(&unblock, LINUX_KICK_SIGNAL);
    pthread_sigmask(SIG_UNBLOCK, &unblock, NULL);
    ThreadStart *start = argument;
    WorkerThread *thread = start->thread;
    thread->guest.tid = (uint32_t)gettid();
    // The guest thread's name (KernelTask.comm): its creator's, which the host thread has already,
    // or the one a snapshot recorded for it (restore_thread names no host thread).
    if (thread->task.comm[0]) prctl(PR_SET_NAME, thread->task.comm, 0, 0, 0);
    // A new guest process's first thread tells its host thread (as kernel_process_forked does).
    if (thread->first_of_process)
        kernel_ptable_set_host(processes(), thread->task.process->pid, getpid(), (int64_t)thread->guest.tid);
    run_thread(thread, thread->start, start); // which frees it
    return NULL;
}

// CLONE_SETTLS (Linux's copy_thread): x86-64's TLS is FS's base, below TASK_SIZE_MAX (else
// EPERM); an IA-32 process's names a struct user_desc, which the new thread's TLS entry is set
// from (*ia32 then, and *desc read and checked: EFAULT, EINVAL), as do_set_thread_area sets the
// child's. A vfork child's, which runs on its parent's thread, is not taken (refactor/57-ia32.md).
#if !defined(__aarch64__)
static int clone_tls(WorkerProcess *self, const KernelCloneArgs *request, LinuxUserDesc *desc, int *ia32) {
    *ia32 = 0;
    if (!(request->flags & KERNEL_CLONE_SETTLS) || self->process.machine != GUEST_X86_64) return 0;
    if (self->process.abi->machine != GUEST_I386) return request->tls >= self->space.high ? -LINUX_EPERM : 0;
    if (request->flags & KERNEL_CLONE_VFORK) return 0;
    if (guest_copy_in(&self->space.memory, request->tls, desc, sizeof(*desc))) return -LINUX_EFAULT;
    // Linux's child takes the entry the descriptor names; it allocates none (-1 is EINVAL). The
    // descriptor is one set_thread_area takes (x86_shadow_tls_area): Linux's tls_desc_okay.
    if (desc->entry < 12 || desc->entry > 14 || !x86_user_desc_tls_okay(desc->base, desc->limit, desc->flags))
        return -LINUX_EINVAL;
    *ia32 = 1;
    return 0;
}

// Sets the new thread's IA-32 TLS entry clone_tls read and checked.
static void clone_tls_apply(LinuxGuestThread *thread, LinuxUserDesc *desc) { worker.engine->tls_area(thread, 1, desc); }
#else
// An AArch64 guest's TLS is the register the clone sets; it has no IA-32 entries.
static int clone_tls(WorkerProcess *self, const KernelCloneArgs *request, LinuxUserDesc *desc, int *ia32) {
    (void)self, (void)request, (void)desc;
    *ia32 = 0;
    return 0;
}

static void clone_tls_apply(LinuxGuestThread *thread, LinuxUserDesc *desc) { (void)thread, (void)desc; }
#endif

// A thread of this process (HostTask.clone_thread, with KernelCloneArgs and the guest tid): a host
// thread that starts in a copy of the caller's guest state, whose host tid it returns. It waits for the process lock, which the caller holds
// until its clone call is done, before it runs guest code.
static int64_t clone_thread(LinuxGuestThread *parent, const uint64_t args[6]) {
    KernelCloneArgs request = {.flags = args[0], .stack = args[1], .parent_tid = args[2],
                               .child_tid = args[3], .tls = args[4]};
    WorkerProcess *self = worker_process(worker_thread(parent)->task.process);
    LinuxUserDesc tls;
    int ia32_tls = 0;
    int tls_error = clone_tls(self, &request, &tls, &ia32_tls);
    if (tls_error) return tls_error;
    // Sharing files or fs state across distinct guest processes requires the
    // in-process table. A host fork would silently give the child a copy.
    if (!worker.multi && (request.flags & (KERNEL_CLONE_FILES | KERNEL_CLONE_FS)) &&
        !(request.flags & KERNEL_CLONE_VM)) return -LINUX_EOPNOTSUPP;
    WorkerThread *child = calloc(1, sizeof(*child));
    if (!child) return -LINUX_ENOMEM;
    child->guest.guest_fs = request.flags & KERNEL_CLONE_SETTLS && !ia32_tls ? request.tls : parent->guest_fs;
    kernel_task_clone(&child->task, &worker_thread(parent)->task, 1);
    int files_error = kernel_task_clone_files(&child->task, &worker_thread(parent)->task, request.flags);
    if (files_error) {
        kernel_task_release(&child->task);
        free(child);
        return files_error;
    }
    child->task.tid = (int32_t)args[5]; // the table's (kernel_clone_task)
    if (request.flags & KERNEL_CLONE_CHILD_CLEARTID)
        child->guest.clear_child_tid = request.child_tid;
    child->guest.task = &child->task;
    int error = worker.engine->clone(parent, &child->guest, request.stack);
    if (!error && ia32_tls) clone_tls_apply(&child->guest, &tls); // checked (clone_tls)
    if (error) {
        kernel_task_release(&child->task);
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
        int refused = pthread_create(&host, &attributes, thread_main, &start);
        if (refused) {
            linux_spawn_limit_report(refused);
            error = -LINUX_EAGAIN;
        }
        pthread_attr_destroy(&attributes);
    }
    if (error) {
        worker.engine->detach(&child->guest);
        kernel_task_release(&child->task);
        if (child != &worker_process(child->task.process)->main_thread) free(child);
        return error;
    }
    while (sem_wait(&start.reported) && errno == EINTR) {}
    sem_destroy(&start.reported);
    if (start.error) return start.error; // the thread released itself
    ++worker_process(child->task.process)->live_threads;
    kernel_task_link(&child->task); // attached now: it can be kicked
    return start.tid;
}

// The AArch64 half of an x86-64 process (--isa aarch64, below): nothing on a host without it.
static void isa_open(WorkerProcess *self, int forked);
static void isa_close(WorkerProcess *self);
static void isa_exec(WorkerProcess *self, WorkerThread *thread);
static void isa_thread_free(WorkerThread *thread);

// The instance ends with its first process (host/linux/broker.h), as it exits or as `vmia stop`
// ends it: what it shared is complete now, and is kept for the next instance
// (refactor/30-persistent-translations.md). Once: the engines keep it at most once.
static void keep_translations(void) {
    linux_shadow_share_keep();
    linux_cross_engine_keep();
}

// The process ends: what it holds of the instance's tmpfs goes first (a host exit closes no guest
// file).
static _Noreturn void exit_process(WorkerProcess *self, int status) {
    gdb_rsp_on_exit(&self->process, (status & 0xff) << 8); // a debugger's session hears of it (engine/shadow/gdb_rsp.h)
    if (self->process.pid == 1 || (processes() && getpid() == (pid_t)processes()->lock_host))
        keep_translations();
    linux_cross_engine_dump_counts();
    // The in-process broker's name goes with the host process (the broker process removes its own).
    posix_control_release(&worker.control.name);
    kernel_builtin_exit(&worker.mounts.vfs);
    kernel_tmpfs_rights_exit(&worker.instance.instance);
    posix_pty_bridge_flush();
    host_leak_check(); // a leak-checking build's report (host/linux/leak_check.h)
    kernel_ptable_exit_begin(processes());
    _exit(status);
}

// The calling guest thread ends. The last thread to end ends the process.
static _Noreturn void exit_thread(LinuxGuestThread *thread, int status) {
    KernelTask *task = &worker_thread(thread)->task;
    WorkerProcess *self = worker_process(task->process);
    kernel_lock_acquire(task, KSYS_LOCK_ALL);
    task->exit_code = status;
    kernel_task_exit(task); // its robust list first, as Linux's mm_release
    if (self->live_threads == 1) {
        if (!ends_alone(self)) {
            kernel_lock_release(task);
            // The process table has the process ending now (kernel_ptable_ending); a test holds it so.
            posix_snapshot_debug_exit_hold(self->process.instance, self->process.pid);
            exit_process(self, status);
        }
        // The host process goes on: run_thread ends the guest process once the thread is let go of.
        self->ended = 1;
        self->exit_code = status;
    }
    --self->live_threads;
    kernel_task_unlink(task);
    WorkerThread *ended = worker_thread(thread);
    ended->ending = 1;
    ended->next_ending = self->ending;
    self->ending = ended;
    // CLONE_CHILD_CLEARTID: what pthread_join waits on, woken as Linux does (a shared futex).
    uint64_t word = thread->clear_child_tid;
    const GuestMemory *memory = &self->space.memory;
    if (word && writable(memory, word, sizeof(uint32_t))) {
        uint32_t *tid = guest_memory_data(memory, word);
        __atomic_store_n(tid, 0, __ATOMIC_RELEASE);
        syscall(SYS_futex, tid, FUTEX_WAKE, 1, NULL, NULL, 0);
    }
    // The locks stay held: run_thread lets go of the thread under them.
    longjmp(ended->exit, 1);
}

// vfork (core/task/vfork.h): the child runs in this worker, on the calling thread, as a process of its
// own (WorkerVfork) until it calls execve, exits or a signal ends it; then the host forks, the new
// host process goes on as the child (or ends as it did), and the thread is the parent's again.
// The parent's other threads go on as the parent meanwhile. The thread blocks the host's signals
// while it moves between the two: its handler posts to the queues it moves.

// Gives back what a vfork child's process holds.
static void release_vfork_child(WorkerVfork *child) {
    WorkerProcess *self = worker_process(&child->child.process);
    for (WorkerVfork **link = &self->running_vforks; *link; link = &(*link)->next_running)
        if (*link == child) {
            *link = child->next_running;
            break;
        }
    if (kernel_vfork_release(&child->child)) free(child);
}

static int64_t start_vfork(KernelTask *task, const KernelCloneArgs *request) {
    LinuxGuestThread *thread = &task_thread(task)->guest;
    WorkerProcess *self = worker_process(task->process);
    WorkerVfork *child = calloc(1, sizeof(*child));
    if (!child) return -LINUX_ENOMEM;
    child->guest_fs = thread->guest_fs;
    child->clear_child_tid = thread->clear_child_tid;
    sigset_t all, previous;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &previous);
    int error = kernel_vfork_start(task, &child->child, request->flags, NULL);
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    if (error) {
        free(child);
        return error;
    }
    child->thread = gettid();
    child->next_running = self->running_vforks;
    self->running_vforks = child;
    if ((request->flags & KERNEL_CLONE_SETTLS) && self->process.abi->machine != GUEST_I386) thread->guest_fs = request->tls;
    thread->clear_child_tid = request->flags & KERNEL_CLONE_CHILD_CLEARTID ? request->child_tid : 0;
    if (request->stack) self->process.abi->set_stack_pointer(task->regs, request->stack);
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

// KernelThreadHost.vfork_end: the vfork child the thread runs ends with wait status `status`, as a
// host process of its own that ends so, or in the table alone; the thread is the parent's again.
static int64_t vfork_end(KernelTask *task, int32_t status) {
    int64_t pid = 0;
    if (worker.multi) {
        kernel_vfork_exit(task, status); // in the table alone (core/task/vfork.h)
    } else {
        // A death by a signal is the kernel's verdict first (kernel_ptable_dying): the host child
        // below may not be let to die of it.
        KernelProcessTable *table = kernel_process_table(task->process);
        if ((status & 0x7f) && table) kernel_ptable_dying(table, task->process->pid, status & 0x7f);
        pid = fork_child(task, task->process->pid, 0);
        if (!pid) {
            if (status & 0x7f) linux_signals_die(status & 0x7f);
            _exit((status >> 8) & 0xff);
        }
        if (pid < 0) pid = -errno;
    }
    return finish_vfork(task, pid);
}

// In the host process a vfork child became: each vfork child of the chain (core/task/vfork.h,
// kernel_vfork_become), the child's own last, whose descriptors and file state are this
// process's by then.
static void release_vfork_chain(void *saved, KernelVforkChild *child) {
    (void)saved;
    guest_fd_table_after_fork(&child->files);
    release_vfork_child((WorkerVfork *)child);
}

// In a fork child: the parent's other threads are not in this process (Linux's fork copies the
// calling thread alone). What the worker and the engine kept for those on `*tasks` goes, as their
// own host threads would have let it go as they ended (thread_main); the main thread's record is
// `self`'s own (main_thread). The list keeps only `keep`, when it is on it.
static void forget_threads(WorkerProcess *self, KernelTask **tasks, const KernelTask *keep) {
    KernelTask *other = *tasks;
    *tasks = NULL;
    for (KernelTask *next; other; other = next) {
        next = other->next_task;
        if (other == keep) {
            other->next_task = NULL;
            *tasks = other;
            continue;
        }
        WorkerThread *thread = task_thread(other);
        worker.engine->forget(&thread->guest);
        isa_thread_free(thread);
        kernel_task_release(other);
        if (thread != &self->main_thread) free(thread);
    }
}

// In a fork child: the threads that were ending as the parent forked (WorkerProcess.ending), as their
// host threads would have let go of them (run_thread). None had begun to: the fork held the locks.
static void forget_ending(WorkerProcess *self) {
    for (WorkerThread *thread = self->ending, *next; thread; thread = next) {
        next = thread->next_ending;
        worker.engine->forget(&thread->guest);
        isa_thread_free(thread);
        kernel_task_release(&thread->task);
        if (thread != &self->main_thread) free(thread);
        else thread->ending = 0;
    }
    self->ending = NULL;
}

static void start_linux_peer_checkpoint_watcher(WorkerProcess *self);

// The calling thread is now the only one of a new host process, guest process `pid`, in the
// middle of a system call whose locks it holds. A vfork child's process becomes the
// WorkerProcess's own (process, files, kernel_files), which no other thread uses any more.
static void become_child_process(KernelTask *task, int32_t pid) {
    WorkerProcess *self = worker_process(task->process);
    kernel_locks_after_fork(task);
    guest_vdso_clock_forked();
    // Discarding copies of the parent's descriptors must only touch the child's holds.
    kernel_local_instance_forked(&worker.instance);
    processes()->self = pid;
    guest_fd_table_after_fork(&self->files);
    // What the other threads' sleeping waits held would keep their descriptions open here.
    kernel_epoll_forked(host_events_registry());
    // The vfork children of the other threads are not in this process: they go, their descriptors
    // and their parents' saved state with them (kernel_vfork_abandon, as darwin_guest.c's fork).
    // This thread's own (the chain it runs) become this process (kernel_vfork_become).
    pid_t parent_thread = (pid_t)task_thread(task)->guest.tid;
    for (WorkerVfork **link = &self->running_vforks; *link;) {
        WorkerVfork *other = *link;
        if (other->thread == parent_thread) {
            link = &other->next_running;
            continue;
        }
        *link = other->next_running;
        // The thread that runs it is on its process's list (kernel_vfork_start), not this one's.
        forget_threads(self, &other->child.process.tasks, NULL);
        guest_fd_table_after_fork(&other->child.files);
        if (kernel_vfork_abandon(&other->child)) free(other);
    }
    task_thread(task)->guest.tid = (uint32_t)gettid();
    self->live_threads = 1;
    KernelVforkChild *child = kernel_vfork_child(task->process);
    if (child) {
        // Its own table already (fork_process made it before the host's fork, where a failure was
        // the call's): nothing to copy, and nothing that can fail.
        GuestFdTable *shared;
        if (kernel_vfork_unshare_files(child, &shared)) fail("cannot copy the descriptors of a fork child");
        guest_fd_table_restore(&self->files, &child->files);
        kernel_files_move(&self->kernel_files, &child->kernel_files, &self->files);
    }
    kernel_seccomp_after_fork(&self->process, task);
    forget_threads(self, &self->process.tasks, task); // after their filters went: a vfork child's task is not on it
    forget_ending(self);
    kernel_vfork_become(task, &self->process, release_vfork_chain);
    kernel_task_alone(task);
    linux_broker_watch(); // the watch it inherited names its parent
    linux_keeper_forked(); // the keeper does not survive fork
    linux_signals_forked(&self->signals);
    kernel_process_forked(task, pid, getpid(), gettid());
    atomic_store(&darwin_relay.closed, 0);
    atomic_store(&darwin_relay.running, 0); // the relay is the parent's
    if (kernel_darwin_active(&self->process)) {
        kernel_darwin_fork(kernel_darwin_state(&self->process));
        kernel_darwin_thread_forked(task);
    }
    // Every description the parent prepared for the child is told it is the child's, with the
    // child's pid: the forking thread's and, if it has its own, the process's, which then go.
    kernel_files_after_fork_with(&self->kernel_files, kernel_task_files(task), 1);
    // Linux's child has the forking thread's files: they are the process's now.
    kernel_task_files_become_process(task, &self->kernel_files, &self->files);
    kernel_host_ready_resume(&worker.instance.host_ready);
    receive_signals(&self->process);
    if (kernel_ptable_needs_child_receiver(processes(), pid) && linux_signals_watch_children(&self->process))
        fail("cannot watch the worker's children");
    start_linux_peer_checkpoint_watcher(self);
}

// A new process (HostTask.fork, with KernelCloneArgs and the guest pid): with CLONE_VM, a vfork child
// (start_vfork); otherwise a host fork of this worker, in which the calling thread is the only one
// and continues on `stack` when one is given. Returns the host pid in the parent.
static int64_t fork_process(KernelTask *task, const uint64_t args[6]) {
    int gate_err = posix_snapshot_freeze_gate(task);
    if (gate_err) return gate_err;
    LinuxGuestThread *thread = &task_thread(task)->guest;
    WorkerProcess *self = worker_process(task->process);
    KernelCloneArgs request = {.flags = args[0], .stack = args[1], .parent_tid = args[2],
                               .child_tid = args[3], .tls = args[4]};
    LinuxUserDesc tls;
    int ia32_tls = 0;
    int tls_error = clone_tls(self, &request, &tls, &ia32_tls);
    if (tls_error) return tls_error;
    if (!task->regs) return -LINUX_ENOSYS; // the engine always hands them over
    int error = linux_signals_watch_children(task->process);
    if (error) return error;
    if (request.flags & KERNEL_CLONE_VM) return start_vfork(task, &request);
    if (worker.multi) return fork_inprocess(task, &request, (int32_t)args[5]);
    // A vfork child that shares its parent's descriptors (CLONE_FILES) forks a copy of them, made
    // here so that without memory for it fork fails with ENOMEM (Linux's dup_fd); the new process
    // keeps it (become_child_process), and this one goes back to the parent's.
    KernelVforkChild *vforked = kernel_vfork_child(task->process);
    GuestFdTable *shared = NULL;
    if (vforked && (error = kernel_vfork_unshare_files(vforked, &shared))) return error;
    pid_t pid = fork_child(task, (int32_t)args[5], request.flags);
    if (pid) {
        int forked = pid < 0 ? -errno : pid;
        if (vforked) kernel_vfork_rejoin_files(vforked, shared);
        return forked;
    }
    become_child_process(task, (int32_t)args[5]);
    keep_shared_memory(self); // inherited (a vfork child's execve starts with none)
    if (ia32_tls) clone_tls_apply(thread, &tls); // checked before the fork (clone_tls)
    else if (request.flags & KERNEL_CLONE_SETTLS) thread->guest_fs = request.tls;
    thread->clear_child_tid = request.flags & KERNEL_CLONE_CHILD_CLEARTID ? request.child_tid : 0;
    if (request.stack) self->process.abi->set_stack_pointer(task->regs, request.stack);
    return 0;
}


// ---- Guest processes in this host process (refactor/22-single-process.md, section 15) ----------
//
// With guest windows (--debug window), a fork makes the child in this host process, and a vfork
// child's execve starts its program in a new guest process here: core does it
// (core/task/inprocess.h), with what this worker gives it (inprocess_ops): a WorkerProcess with a
// window of its own and the engine of it, the engine's fork of a thread, the program's load, a host
// thread to start. The first process of the host process, the root, ends the host process when it
// ends, as without windows (it is the instance's first: the instance ends with it); any other ends
// alone: its threads end as they reach the kernel, and once the last is let go of (run_thread),
// kernel_inprocess_end lets go of the process.

static int ends_alone(const WorkerProcess *self) { return kernel_inprocess_ends_alone(worker.inprocess, &self->process); }

__attribute__((noreturn)) static void thread_exit(KernelTask *task, int status) { exit_thread(&task_thread(task)->guest, status); }
__attribute__((noreturn)) static void process_exit(KernelTask *task, int status) { exit_process(worker_process(task->process), status); }
__attribute__((noreturn)) static void process_dies(KernelTask *task, int signal) {
    (void)task;
    kernel_ptable_exit_begin(processes());
    linux_signals_die(signal);
}

// How a guest thread of this worker ends, or its process, between its runs of guest code
// (core/task/guest_thread.h).
static const KernelThreadHost thread_host = {.inprocess = &worker.inprocess,
                                             .thread_exit = thread_exit,
                                             .process_exit = process_exit,
                                             .process_dies = process_dies,
                                             .vfork_end = vfork_end,
                                             .dying = gdb_rsp_on_exit};

// A window of the kind the first process has (--debug window), for `self`. 0 or a negative errno.
static int open_window(WorkerProcess *self) {
    if (worker.window.kind == WINDOW_SETTING_LINEAR)
        return linux_memory_init_window(&self->space, LINUX_GUEST_ABI.page_size, GUEST_BASE, worker.window.bytes,
                                        &self->process.locks.mm);
    return linux_memory_init_chunked(&self->space, LINUX_GUEST_ABI.page_size, GUEST_BASE, worker.window.bytes,
                                     worker.window.shift, &self->process.locks.mm);
}

// HostProc.end_alone (host/linux/signals.h).
static int end_alone_signal(KernelProcess *process, int signal) {
    return kernel_inprocess_end_signal(worker.inprocess, process, signal);
}

static KernelInprocessChild child_of(WorkerProcess *self) {
    return (KernelInprocessChild){.process = &self->process, .task = &self->main_thread.task, .files = &self->files,
                                  .kernel_files = &self->kernel_files, .host = self};
}

// KernelInprocessOps.process_new: a WorkerProcess with an empty window like the creator's, and the
// engine of it.
static int process_new(void *context, KernelTask *creator, KernelInprocessChild *out) {
    (void)context;
    WorkerProcess *child = make_process();
    if (!child) return -LINUX_ENOMEM;
    child->process.machine = creator->process->machine;
    child->process.abi = creator->process->abi;
    child->process.signal_layout = creator->process->signal_layout;
    child->kernel_files.machine = creator->process->files->machine;
    int error = open_window(child);
    if (error) {
        free(child);
        return error;
    }
    linux_memory_set_compat32(&child->space, worker_process(creator->process)->space.compat32);
    child->space.memory.objects = worker_process(creator->process)->space.memory.objects;
    if (worker.engine->open(&child->space, &child->engine)) {
        linux_memory_destroy(&child->space);
        free(child);
        return -LINUX_ENOMEM;
    }
    isa_open(child, 1);
    child->main_thread.guest.task = &child->main_thread.task;
    *out = child_of(child);
    return 0;
}

static MmSpace process_space(void *context, KernelProcess *process) {
    (void)context;
    return linux_memory_view(&worker_process(process)->space);
}

static void space_forked(void *context, KernelInprocessChild *child, KernelProcess *parent) {
    (void)context;
    WorkerProcess *self = child->host, *from = worker_process(parent);
    self->space.brk_start = from->space.brk_start;
    self->space.brk = from->space.brk;
}

static int thread_fork(void *context, KernelTask *parent, KernelInprocessChild *child, const KernelCloneArgs *request) {
    (void)context;
    LinuxGuestThread *from = &task_thread(parent)->guest;
    WorkerProcess *self = child->host;
    LinuxGuestThread *first = &self->main_thread.guest;
    first->guest_fs = request->flags & KERNEL_CLONE_SETTLS ? request->tls : from->guest_fs;
    first->clear_child_tid = request->flags & KERNEL_CLONE_CHILD_CLEARTID ? request->child_tid : 0;
    return worker.engine->fork(from, first, self->engine, request->stack);
}

// KernelInprocessOps.load: `program`, a LinuxPreparedProgram, is the child's from now on.
static int load_program(void *context, KernelInprocessChild *child, void *program) {
    (void)context;
    WorkerProcess *self = child->host;
    self->current_program = *(LinuxPreparedProgram *)program;
    WorkerThread *first = &self->main_thread;
    LinuxDarwinExecInfo dinfo;
    darwin_arena(&self->space, &self->current_program.program);
    linux_capture_darwin_exec(&dinfo, &self->current_program.program);
    int error = linux_program_install(&self->space, &worker.instance.instance, &self->current_program,
                                      &worker.cpu_aux, &first->start_program);
    if (!error) {
        program_installed(self, &first->start_program);
        linux_activate_program(&self->process, &first->task, &first->start_program,
                               &self->current_program.program.exec, &dinfo, 0);
        first->start = &first->start_program;
    } else {
        linux_drop_darwin_exec(&dinfo);
    }
    return error;
}

static int64_t thread_start(void *context, KernelInprocessChild *child, int at_program) {
    (void)context;
    WorkerThread *first = &((WorkerProcess *)child->host)->main_thread;
    first->first_of_process = 1;
    if (!at_program) first->start = NULL;
    return start_thread(first);
}

static void process_release(void *context, KernelInprocessChild *child) {
    (void)context;
    WorkerProcess *self = child->host;
    linux_signals_close(&self->signals);
    isa_close(self);
    if (self->engine) worker.engine->close(self->engine);
    linux_memory_destroy(&self->space);
    linux_program_release(&self->current_program);
    free_snapshot_mappings(self);
    kernel_darwin_detach(&self->process);
    free(self); // no signalfd names it now (kernel_signalfd_process_end)
}

static const KernelInprocessOps inprocess_ops = {
    .process_new = process_new, .space = process_space, .space_forked = space_forked, .thread_fork = thread_fork,
    .load = load_program, .thread_start = thread_start, .process_release = process_release,
};

// fork without CLONE_VM (fork_process): the child, guest process `pid`, in this host process.
static int64_t fork_inprocess(KernelTask *task, const KernelCloneArgs *request, int32_t pid) {
    return kernel_inprocess_fork(worker.inprocess, task, request, pid);
}

// execve of a vfork child (exec_program, with `prepared` checked and nothing ended yet): the clone's
// result, as finish_vfork's.
static int64_t exec_inprocess(KernelTask *task, LinuxPreparedProgram *prepared) {
    int64_t started = kernel_inprocess_exec(worker.inprocess, task, &prepared->program.exec, prepared);
    if (started < 0) {
        linux_program_release(prepared);
        return started;
    }
    return finish_vfork(task, started);
}

// The last thread of `self`, which ends alone, was let go of (run_thread).
static void end_alone_process(WorkerProcess *self) {
    KernelInprocessChild child = child_of(self);
    kernel_inprocess_end(worker.inprocess, &child, self->exit_code);
}

// What /proc shows of the program `self` now runs, as its own: the file system is the host process's
// root's; another guest process of the host process shows what the process table has of it
// (core/fs/procfs.c).
static void set_process_info(WorkerProcess *self) {
    if (worker.multi && &self->process != worker.inprocess_storage.set.root) return;
    kernel_program_show(&worker.mounts.vfs, &self->current_program.program);
}

// execve (HostTask.execve: path, argv, envp), in the phases of refactor/35-exec-phases.md.
// execve is core's (core/task/execve.h); the worker says how a vfork child's program starts
// elsewhere and how the image is replaced.

// KernelExecHost.start_elsewhere: in a new guest process of this host process when it runs
// several; else a clean worker of the zygote's runs it; or, with a descriptor that cannot travel to
// one, a host fork of this worker, which this thread then is.
static int exec_elsewhere(void *context, KernelTask *task, KernelProgram *program, KernelFiles **files,
                          int64_t *result) {
    (void)context;
    if (worker.multi) {
        LinuxPreparedProgram prepared = {.program = *program};
        *program = (KernelProgram){0};
        *result = exec_inprocess(task, &prepared);
        return 1;
    }
    int64_t started = kernel_exec_record_start(task, program, &host_file_handoff, KERNEL_HANDOFF_EVERY);
    if (started >= 0) {
        *result = finish_vfork(task, started);
        return 1;
    }
    int32_t child = task->process->pid;
    KernelItimerState real; // which execve keeps, and the host's fork does not (kernel_signal_on_fork)
    kernel_timers_export_real(task->process, &real);
    pid_t pid = fork_child(task, child, 0);
    if (pid) {
        *result = pid < 0 ? -errno : finish_vfork(task, pid);
        return 1;
    }
    become_child_process(task, child);
    kernel_timers_import_real(task->process, &real);
    *files = task->process->files;
    return 0;
}

// KernelExecHost.replace: the engine forgets the old program's code, the address space its
// mappings, and the new program is installed in it.
// The plan of a program file for `machine`; an AArch64 process takes Mach-O files as well.
// `why` (or NULL) gets the reason, for the user, of a program the instance does not run.
static int prepare_program(KernelFiles *files, GuestMachine machine, KernelProgram *program, const char **why) {
    int error = machine == GUEST_AARCH64 ? kernel_program_prepare_darwin(files, machine, program)
                                         : kernel_program_prepare(files, machine, program);
    return error ? error : kernel_program_admit(processes(), program, why);
}

static int exec_prepare(void *context, KernelFiles *files, KernelProgram *program) {
    KernelProcess *proc = (KernelProcess *)context;
    if (wasm32_is_magic(program->exec.contents.data, program->exec.contents.size)) {
        program->machine = proc ? proc->machine : LINUX_GUEST_MACHINE;
        return 0;
    }
    GuestMachine target = proc ? kernel_program_machine(proc, &program->exec) : LINUX_GUEST_MACHINE;
    return prepare_program(files, target, program, NULL);
}

static const LinuxEngine *engine_of(const WorkerProcess *self, GuestMachine program);

// The process, whose memory is empty and whose only thread is the calling one, goes on in `next`, the
// engine of its new program: the thread's old engine lets go of it and of the memory. The host's
// signals wait, as the thread is no guest's in between.
static void change_engine(WorkerProcess *self, WorkerThread *thread, const LinuxEngine *next) {
    sigset_t every, before;
    sigfillset(&every);
    pthread_sigmask(SIG_BLOCK, &every, &before);
    worker.engine->detach(&thread->guest);
    worker.engine->close(self->engine);
    self->engine = NULL;
    worker.engine = next;
    const char *message = next->init(&worker.engine_config);
    if (!message) message = next->open(&self->space, &self->engine);
    int error = message ? -LINUX_ENOMEM : next->attach(&thread->guest, self->engine, thread->dispatch_top);
    if (error) fail(message ? message : "cannot start the program's engine"); // nothing is left to end
    thread->engine_changed = 1;
    pthread_sigmask(SIG_SETMASK, &before, NULL);
}

static int exec_replace(void *context, KernelTask *task, KernelProgram *program) {
    (void)context;
    if (wasm32_is_magic(program->exec.contents.data, program->exec.contents.size)) {
        WorkerProcess *self = worker_process(task->process);
        kernel_process_show(&self->process, &program->exec);
        kernel_task_name_after(task, &program->exec);
        char werr[256] = {0};
        int rc = wasm32_guest_run(task, program->exec.contents.data, program->exec.contents.size,
                                  program->exec.program[0] ? program->exec.program : program->exec.path,
                                  program->exec.argc, program->exec.argv, program->exec.envc, program->exec.envp,
                                  0, NULL, 0, werr, sizeof(werr));
        if (rc == 125 && werr[0]) fprintf(stderr, "vmia: %s\n", werr);
        _exit(rc & 0xff);
    }
    LinuxGuestThread *thread = &task_thread(task)->guest;
    WorkerProcess *self = worker_process(task->process);
    if (self->space.memory.lazy) {
        self->space.memory.lazy = NULL;
        linux_snapshot_lazy_stop(&self->lazy_host);
    }
    linux_darwin_quiesce(task, 1);
    worker.engine->exec(self->engine);
    isa_exec(self, task_thread(task));
    linux_memory_reset(&self->space);
    thread->guest_fs = 0;
    thread->clear_child_tid = 0;
    linux_program_release(&self->current_program);
    self->current_program = (LinuxPreparedProgram){.program = *program};
    *program = (KernelProgram){0};
    LinuxProgram start;
    LinuxDarwinExecInfo dinfo;
    darwin_arena(&self->space, &self->current_program.program);
    linux_capture_darwin_exec(&dinfo, &self->current_program.program);
    int error = linux_program_install(&self->space, &worker.instance.instance, &self->current_program, &worker.cpu_aux,
                                      &start);
    if (error) {
        linux_drop_darwin_exec(&dinfo);
        return error;
    }
    program_installed(self, &start);
    linux_activate_program(&self->process, task, &start, &self->current_program.program.exec, &dinfo, 0);
    linux_darwin_quiesce(task, 0);
    const LinuxEngine *next = engine_of(self, start.machine);
    set_process_info(self);
    if (next != worker.engine) {
        change_engine(self, task_thread(task), next);
        task->regs = (GuestContext *)(void *)task_thread(task)->exec_regs;
    }
    worker.engine->start(thread, &start, task->regs);
    return 0;
}

static const KernelExecHost exec_host = {
    .prepare = exec_prepare,
    .start_elsewhere = exec_elsewhere,
    .replace = exec_replace,
};

static int64_t exec_program(KernelTask *task, const uint64_t args[6]) {
    int gate_err = posix_snapshot_freeze_gate(task);
    if (gate_err) return gate_err;
    return kernel_execve(task, task->process->files, task->process->memory, args, &exec_host, task->process);
}

// Ports the host may reach the guest's sockets at (-p):
// "[ADDRESS:]HOST_PORT:GUEST_PORT[/tcp|/udp]".
static void publish_ports(const RunStrings *ports) {
    for (size_t i = 0; i < ports->count; ++i) {
        KernelLoopbackName name;
        if (kernel_loopback_parse_publish(ports->items[i], &name) ||
            worker.instance.instance.loopback(&worker.instance.instance, KERNEL_LOOPBACK_PUBLISH, &name, &name))
            fail_setting("-p", "must be [ADDRESS:]HOST_PORT:GUEST_PORT[/tcp|/udp], with each guest port once");
    }
}

// The test-only operation (core/guest.h): a descriptor's host file descriptor, or one imported from
// another process of the instance through its broker.
static int64_t test_handle(KernelTask *task, const uint64_t args[6]) {
    if (!worker.test_hooks) return -LINUX_ENOSYS;
    GuestFdTable *table = files_of(task);
    if (args[0] == GUEST_TEST_HOST_HANDLE) {
        const GuestFdResource *file = guest_fd_get(table, (int)args[1]);
        int fd = file ? host_file_fd(file) : -1;
        return fd >= 0 ? fd : -LINUX_EBADF;
    }
    Instance *instance = task->process->instance;
    int64_t fd;
    int error = instance->import_handle(instance, (int32_t)args[2], (int64_t)args[3], &fd);
    GuestFdResource file;
    if (!error) error = instance->open_handle(instance, fd, KOPEN_RDWR, &file);
    return error ? error : guest_fd_add(table, file, GUEST_FD_CLOEXEC);
}

// ---- The worker's part of its processes' Host (core/host.h) --------------------------------------

static LinuxAddressSpace *space_of(KernelTask *task) { return &worker_process(task->process)->space; }

static int64_t mem_map(KernelTask *task, const uint64_t args[6]) {
    return map(worker_process(task->process), files_of(task), args);
}
static int64_t mem_map_aligned(KernelTask *task, const uint64_t args[6], uint64_t alignment) {
    WorkerProcess *self = worker_process(task->process);
    if (!(args[3] & MAP_ANONYMOUS)) return -LINUX_ENOSYS;
    int64_t result = linux_memory_map_aligned(&self->space, args, NULL, alignment);
    if (result >= 0 && (args[3] & MAP_TYPE) != MAP_PRIVATE) keep_shared_memory(self);
    return result;
}
static int64_t mem_unmap(KernelTask *task, uint64_t address, uint64_t size) {
    return linux_memory_unmap(space_of(task), address, size);
}
static int64_t mem_protect(KernelTask *task, uint64_t address, uint64_t size, uint64_t prot) {
    return linux_memory_protect(space_of(task), address, size, prot);
}
static int64_t mem_remap(KernelTask *task, const uint64_t args[6]) { return linux_memory_remap(space_of(task), args); }
static int64_t mem_advise(KernelTask *task, uint64_t address, uint64_t size, uint64_t advice) {
    return linux_memory_advise(space_of(task), address, size, advice);
}
static int64_t mem_mincore(KernelTask *task, uint64_t address, uint64_t size, uint64_t vector) {
    return linux_memory_mincore(space_of(task), address, size, vector);
}
static int64_t mem_sync(KernelTask *task, uint64_t address, uint64_t size, uint64_t flags) {
    int64_t result = linux_memory_sync(space_of(task), address, size, flags);
    // As fsync of the mapped file: the host's msync is no more than this machine's part. A version is of
    // the whole volume, so it does not matter which file it was.
    const InstanceWorkspace *workspace = &worker.instance.instance.workspace;
    if (!result && (flags & MS_SYNC) && workspace->commit) result = workspace->commit(workspace->context);
    return result;
}
static uint64_t mem_brk(KernelTask *task, uint64_t address) { return linux_memory_brk(space_of(task), address); }

static int64_t task_clone_thread(KernelTask *task, const uint64_t args[6]) {
    return clone_thread(&task_thread(task)->guest, args);
}
static int64_t task_set_tid_address(KernelTask *task, uint64_t address) {
    task_thread(task)->guest.clear_child_tid = address; // core/ answers with the guest tid
    return 0;
}
static int64_t task_arch_prctl(KernelTask *task, uint64_t code, uint64_t address) {
    return worker.engine->arch_prctl(&task_thread(task)->guest, code, address);
}
#if !defined(__aarch64__)
static int64_t task_modify_ldt(KernelTask *task, const LinuxUserDesc *desc, int old_mode, void *bytes, size_t size) {
    return worker.engine->modify_ldt ? worker.engine->modify_ldt(&task_thread(task)->guest, desc, old_mode, bytes, size)
                                     : -LINUX_ENOSYS;
}

static int64_t task_tls_area(KernelTask *task, int set, LinuxUserDesc *desc) {
    return worker.engine->tls_area ? worker.engine->tls_area(&task_thread(task)->guest, set, desc) : -LINUX_ENOSYS;
}
#endif
static void task_thread_bases(KernelTask *task, int set, uint64_t bases[2]) {
    worker.engine->thread_bases(&task_thread(task)->guest, set, bases);
}

static const HostMem host_mem = {
    .map = mem_map, .map_aligned = mem_map_aligned, .unmap = mem_unmap, .protect = mem_protect,
    .remap = mem_remap, .advise = mem_advise,
    .mincore = mem_mincore, .sync = mem_sync, .brk = mem_brk, .map_file = map_file,
};
static const HostTask host_task = {
    .clone_thread = task_clone_thread, .fork = fork_process, .execve = exec_program, .futex = futex,
    .futex_wait_until = futex_wait_until, .futex_wake_private = futex_wake_private,
    .set_tid_address = task_set_tid_address, .arch_prctl = task_arch_prctl, .thread_bases = task_thread_bases,
#if !defined(__aarch64__)
    .tls_area = task_tls_area,
    .modify_ldt = task_modify_ldt,
#endif
    .usage = usage, .test_handle = test_handle, .clone_fs_vfork = 1,
};


#if !defined(__aarch64__)
static void isa_run(LinuxGuestThread *thread, GuestSyscall *call);
#endif

// The end of a call (kernel_thread_syscall_end). Returns 1 after an execve into another engine
// (change_engine), which the thread then enters with the call's registers.
static int end_call(LinuxGuestThread *thread, GuestSyscall *call, GuestSyscallResult result) {
    WorkerThread *self = worker_thread(thread);
    int engine_changed = self->engine_changed;
    self->engine_changed = 0;
    if (engine_changed) call->regs = (GuestContext *)(void *)self->exec_regs;
    kernel_thread_syscall_end(&thread_host, &self->task, call, result);
    return engine_changed;
}

// core takes the locks of the call's class and returns with them held; it also ends a thread
// that another thread's execve ends (GUEST_EXIT_THREAD).
static void handle_syscall(LinuxGuestThread *thread, GuestSyscall *call) {
    KernelTask *task = &worker_thread(thread)->task;
    guest_vdso_clock_tick(); // the vDSO's clocks kept current, before the call takes any lock
    if (__builtin_expect(kernel_darwin_active(task->process), 0)) {
        KernelTask *prev_current = kernel_current;
        kernel_current = task;
        const uint64_t tls_before = thread->guest_fs;
        GuestSyscallResult result = kernel_darwin_call(task, linux_darwin_host(), call, &thread->guest_fs);
        if (thread->guest_fs != tls_before) {
            uint64_t bases[2] = {thread->guest_fs, 0};
            worker.engine->thread_bases(thread, 1, bases);
        }
        const int engine_changed = end_call(thread, call, result);
        task->regs = NULL;
        kernel_current = prev_current;
        if (engine_changed) worker.engine->enter(thread, call->regs);
        return;
    }
    GuestSyscallResult result = task->process->abi->machine == GUEST_AARCH32 ? linux_aarch32_syscall(task, call)
                                : task->process->machine == GUEST_AARCH64 ? linux_aarch64_syscall(task, call)
#if !defined(__aarch64__)
                                : call->abi == GUEST_I386                  ? linux_ia32_syscall(task, call)
#endif
                                                                           : LINUX_GUEST_SYSCALL(task, call);
#if !defined(__aarch64__)
    // An ioctl that took a VMIA_ISA_RUN (core/fs/isa_dev.h): the thread runs the AArch64 code before
    // the ioctl ends, with none of its locks.
    if (__builtin_expect(task->isa != NULL, 0) && kernel_isa_pending(task) && !result.exited) {
        isa_run(thread, call);
        return;
    }
#endif
    // Not back into the engine that made the call, which let go of the thread. Its frames stay below
    // the new one's on the dispatch stack, once: the shadow engine starts at the stack's top again.
    if (end_call(thread, call, result)) worker.engine->enter(thread, call->regs);
}

static void thread_failed(LinuxGuestThread *thread) { exit_thread(thread, EXIT_WORKER_FAILURE); }

// A safe point of the guest thread (LinuxEngineConfig.safe_point): its pending signals delivered,
// or the fault of its instruction; or its end, when another thread's execve ends it.
static void safe_point(LinuxGuestThread *thread, GuestContext *regs, const KernelGuestFault *fault) {
    atomic_store(&thread->interrupted, 0); // kicks that come from here on stop it again
    KernelTask *task = &worker_thread(thread)->task;
    if (kernel_darwin_active(task->process) && regs) {
        const GuestAarch64Registers r = guest_aarch64_registers(regs);
        *r.pc = kernel_darwin_recover_pc(task, *r.pc);
#if defined(__aarch64__)
        // Darwin binaries (Apple Silicon / iOS) emit ARMv8.2+ FP16, DotProd and SHA3 instructions
        // without probing HWCAP. On ARMv8.0-A hosts (e.g. Snapdragon 660 / Cortex-A72), emulate
        // them cleanly via VMIA's SoftFloat-backed advsimd executor instead of delivering SIGILL.
        if (fault && fault->signal == SIGILL && (fault->code == ILL_ILLOPC || fault->code == ILL_ILLOPN) &&
            *r.pc >= 0x1000u && (*r.pc & 3u) == 0) {
            uint32_t insn = 0;
            if (guest_copy_in(task->process->memory, *r.pc, &insn, sizeof(insn)) == 0) {
                AArch64CpuState emu;
                memset(&emu, 0, sizeof(emu));
                aarch64_cpu_state_load(&emu, regs);
                if (aarch64_advsimd_exec(&emu, insn,
                                         AARCH64_FEATURE_FP16 | AARCH64_FEATURE_DOTPROD | AARCH64_FEATURE_SHA3) == 0) {
                    emu.pc += 4;
                    aarch64_cpu_state_save(&emu, regs);
                    kernel_thread_safe_point(&thread_host, task, regs, NULL);
                    return;
                }
            }
        }
#endif
        // An undefined instruction's word is in the syndrome: how one the translator lacks is found.
        if (fault && (fault->signal == SIGILL || linux_darwin_service_trace_enabled())) {
            uint32_t insn = 0;
            if (fault->signal == SIGILL && *r.pc >= 0x1000u && (*r.pc & 3u) == 0)
                (void)guest_copy_in(task->process->memory, *r.pc, &insn, sizeof(insn));
            fprintf(stderr, "vmia: Darwin thread %d: signal %d (code %d) at pc %#llx (insn %#010x), address %#llx, syndrome %#x, x30 %#llx\n",
                    task->tid, fault->signal, (int)fault->code, (unsigned long long)*r.pc, insn,
                    (unsigned long long)fault->address, (unsigned)fault->esr, (unsigned long long)r.x[30]);
        }
    }
    kernel_thread_safe_point(&thread_host, task, regs, fault);
}

// The host thread's part in running a guest thread, on a dispatch stack inside its own stack, so
// that exit_thread's longjmp goes back up the same stack. `program` starts a process; without one
// the thread continues where clone left it, once its creator's clone call is done.
//
// The dispatch stack's pages are touched as the engine's calls reach them, not here: GCC's stack
// clash protection (a distribution default) would touch all 256 of them as the frame is made, a
// seventh of a process's start. It has nothing to protect: a thread's stack is made big enough
// for the frame (HOST_THREAD_STACK_BYTES), and below the main thread's stack Linux leaves at
// least its guard gap and then 128 MB unmapped, so a frame of this size cannot skip into another
// mapping.
#if defined(__GNUC__) && !defined(__clang__)
__attribute__((optimize("no-stack-clash-protection")))
#endif
static __attribute__((noinline)) _Noreturn void run_on_dispatch_stack(WorkerThread *thread,
                                                                      const LinuxProgram *program,
                                                                      ThreadStart *start) {
    _Alignas(16) unsigned char dispatch[DISPATCH_STACK_BYTES];
    thread->guest.task = &thread->task;
    thread->dispatch_top = dispatch + sizeof(dispatch);
    int error = worker.engine->attach(&thread->guest, worker_process(thread->task.process)->engine, thread->dispatch_top);
    // A kick can come from here on, before the thread has its registers (restore, start below):
    // another thread's signal for it, or a restored terminal's SIGWINCH (kernel_pty_console_attached).
    // --debug attach-kick sends one here, where a busy host delivers one now and then.
    if (!error && worker.attach_kick) linux_thread_kick(&thread->guest);
    if (!error && thread->restored) {
        error = worker.engine->restore(&thread->guest, thread->restored, thread->restored_size);
        uint64_t bases[2] = {thread->guest.guest_fs, thread->restored_gs};
        if (!error) worker.engine->thread_bases(&thread->guest, 1, bases);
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
    // The creator's clone call is done once its KSYS_LOCK_ALL is let go, which KSYS_LOCK_SIGNAL (`mm` and `signals`) waits for.
    // Not ALL itself: a writer waiting for `mm` would hold back the creator's next call (a
    // reader) and cost the pair a context switch for each thread made. A new guest process's first
    // thread waits likewise until its creator has listed it (start_child).
    kernel_lock_acquire(&thread->task, KSYS_LOCK_SIGNAL);
    kernel_lock_release(&thread->task);
    // A thread entering guest code (a new program, a restored thread with signals queued by
    // console attach, or a newly cloned thread) looks at deliverable signals before its first
    // instruction, as Linux's return to user mode does.
    if (kernel_signal_deliverable(&thread->task)) atomic_store(&thread->guest.interrupted, 1);
    if (program) worker.engine->start(&thread->guest, program, NULL);
    worker.engine->resume(&thread->guest);
    abort(); // resume does not return
}

// Runs `thread` on this host thread until the guest thread ends, then lets go of it: what the
// engine and the kernel kept for it, and its record unless it is the main thread's
// (WorkerProcess.main_thread). A thread that ended (exit_thread) comes back holding the process's locks
// and on WorkerProcess.ending, and all of it goes under them, the record last, before the locks do: a
// fork in between would copy a record half let go of, or one that nobody owns.
static void run_thread(WorkerThread *thread, const LinuxProgram *program, ThreadStart *start) {
    if (!setjmp(thread->exit)) run_on_dispatch_stack(thread, program, start);
    WorkerProcess *self = worker_process(thread->task.process);
    worker.engine->detach(&thread->guest);
    isa_thread_free(thread);
    kernel_task_release(&thread->task);
    KernelLockHold hold = {0};
    int last = 0; // the last thread of a guest process that ends alone (exit_thread)
    if (thread->ending) { // else it never started (run_on_dispatch_stack), and holds nothing
        for (WorkerThread **link = &self->ending; *link; link = &(*link)->next_ending)
            if (*link == thread) {
                *link = thread->next_ending;
                break;
            }
        thread->ending = 0;
        last = self->ended && !self->live_threads && !self->ending;
        hold = kernel_lock_take_off(&thread->task);
    }
    // The analyzer cannot follow worker_process (the record found through its memory) back to the
    // record `thread` is in: it would take the main thread for one of the others.
#ifndef __clang_analyzer__
    if (thread != &self->main_thread) free(thread);
#endif
    if (hold.locks) kernel_lock_drop(hold);
    if (last) end_alone_process(self);
}

static void install_standard_streams(WorkerProcess *self) {
    for (int fd = 0; fd < 3; ++fd) {
        int copy = fcntl(fd, F_DUPFD_CLOEXEC, 3);
        if (copy < 0) continue; // a closed standard stream stays closed in the guest
        GuestFdResource stream;
        if (host_file_open(copy, NULL, &kernel_block_hooks, &stream) || guest_fd_install(&self->files, fd, stream, 0) < 0)
            fail("cannot install the standard streams");
        // Its name below /dev/pts, when it is one of the host's pseudo-terminals.
        kernel_devfs_give_terminal(&worker.mounts.vfs.dev, &stream);
        // The host's controlling terminal is the guest's first session's too (core/task/sys_process.h,
        // "Terminals"); the host's session and groups stay as they are.
        if (isatty(fd) && tcgetsid(fd) == getsid(0) && !worker.host_terminal)
            worker.host_terminal = kernel_terminal_inherit(&self->main_thread.task, &stream);
    }
}

// A serial port the instance gives the guest (KernelSerialDevices.open).
static int open_serial(const void *context, unsigned port, uint64_t kflags, GuestFdResource *out) {
    if ((kflags & KOPEN_ACCMODE) == KOPEN_ACCMODE) return -LINUX_EINVAL;
    // With a broker process, the broker opens it: a worker in its sandbox opens no host path.
    int fd, error = worker.multi ? host_serial_open(context, port, (unsigned)kflags, &fd)
                                 : linux_broker_serial_open(port, (unsigned)kflags, &fd);
    if (error) return -(int)linux_errno_from_posix(error);
    return host_serial_file(fd, port, &kernel_block_hooks, out);
}

// /dev/tty (KernelDevFs.open_terminal): the guest's controlling terminal `terminal`, a device
// number as file_terminal (host/posix/host_file.c) gives it. A pseudo-terminal replica opens by
// its name; any other terminal only when it is the host's own controlling terminal.
static int open_terminal(uint32_t terminal, uint64_t kflags, KernelOpened *out) {
    enum { PTS_MAJOR = 136, PTS_MAJORS = 8 };
    unsigned major_number = (terminal >> 8) & 0xfff, minor_number = (terminal & 0xff) | ((terminal >> 12) & 0xfff00);
    int flags = host_open_flags(kflags);
    if (flags < 0) return -LINUX_EINVAL;
    for (unsigned port = 1; port <= KERNEL_SERIAL_PORTS; ++port) {
        KernelStat status;
        if (!kernel_serial_has(worker.serial.ports, port)) continue;
        kernel_serial_stat(port, &status);
        if (status.rdev != terminal) continue;
        *out = (KernelOpened){0};
        return open_serial(&worker.serial, port, kflags, &out->resource);
    }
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

// --serial HOST GUEST: HOST may be a link to the device (/dev/serial/by-id/...); the port is the
// device it names now, by its number (host/posix/serial.h). Before the broker starts, which opens
// the ports for the workers (they open no host path themselves, host/linux/broker.h): it has the
// table as this process had it then.
static void authorize_serial_ports(const RunSpec *spec) {
    worker.serial.by_number = 1;
    for (size_t i = 0; i < spec->serial_count; ++i) {
        const RunSerial *serial = &spec->serials[i];
        char device[PATH_MAX];
        int error = realpath(serial->host, device) ? host_serial_authorize(&worker.serial, device, serial->guest, 0) : errno;
        if (error) {
            char what[2 * PATH_MAX];
            snprintf(what, sizeof(what), "--serial %s %s", serial->host, serial->guest);
            fail_setting(what, error == EINVAL ? "the guest's port is /dev/ttyUSBn or /dev/ttyACMn"
                               : error == ENOTTY ? "is no character device"
                               : error == EEXIST ? "the guest's port, or the host's device, is given already" : strerror(error));
        }
    }
}

// The ports authorize_serial_ports gave are the guest's devices.
static void give_serial_ports(void) {
    host_file_set_serials(&worker.serial);
    worker.mounts.vfs.dev.serial = (KernelSerialDevices){.ports = worker.serial.ports, .open = open_serial, .context = &worker.serial};
}


// The process /proc/self is: the calling thread's (a vfork child's on its thread), else this host
// process's own.
static int64_t process_id(void) { return kernel_current ? kernel_current->process->pid : processes()->self; }
static int64_t parent_process_id(void) {
    int32_t parent = kernel_ptable_parent(processes(), (int32_t)process_id());
    return parent < 0 ? 0 : parent;
}

// The guest's mount table: its root directory, the kernel's file systems, and the lower layers
// below / and /dev.
// The cache policy of a host directory (RunMount.cache), `confined` when it is not the host's
// own root.
static int cache_policy(const RunMount *mount, int confined) {
    if (mount->immutable) return KERNEL_FS_CACHE_IMMUTABLE;
    switch (mount->cache) {
    case RUN_CACHE_TRUST: return KERNEL_FS_CACHE_TRUST;
    case RUN_CACHE_REVALIDATE: return KERNEL_FS_CACHE_REVALIDATE;
    case RUN_CACHE_NONE: return KERNEL_FS_CACHE_NONE;
    case RUN_CACHE_DEFAULT: break;
    }
    return confined ? KERNEL_FS_CACHE_TRUST : KERNEL_FS_CACHE_REVALIDATE;
}

// Opens the host directory of `mount` as `directory`, and gives the layer the guest sees of it:
// the directory as a Linux file system (`host`, core/fs/hostfs.h), or its index (`index`) when
// nothing changes it. *flags gets the mount's.
static KernelFsLayer open_directory(const RunMount *mount, const char *option, DirFs *directory, KernelHostfs *host,
                                    KernelIndexFs *index, unsigned *flags) {
    int error = dir_fs_init(directory, mount->host, &kernel_block_hooks);
    if (error) {
        // The path and the reason: the commonest mistake is a --root that is not there.
        char message[PATH_MAX + 96];
        snprintf(message, sizeof(message), "cannot open the host directory %s: %s", mount->host, strerror(-error));
        fail_setting(option, message);
    }
    directory->cache = cache_policy(mount, directory->confined);
    kernel_hostfs_init(host, &dir_fs_hostfs, directory, dir_fs_root(directory), &worker.instance.instance,
                       &kernel_block_hooks);
    KernelFsLayer layer = {kernel_hostfs_ops(host), host, dir_fs_root(directory)};
    *flags = mount->read_only ? KERNEL_MOUNT_READ_ONLY : 0;
    if (directory->cache == KERNEL_FS_CACHE_IMMUTABLE) {
        if (kernel_indexfs_init_layer(index, layer)) fail_setting(option, "cannot index the host directory");
        layer = (KernelFsLayer){kernel_indexfs_ops_of(index), index, kernel_indexfs_root(index)};
        *flags = KERNEL_MOUNT_READ_ONLY;
    }
    return layer;
}

// Maps the rootfs pack --root names, read-only, for as long as the worker runs, as the root's
// layer (core/fs/imagefs.h): its descriptor is what the loader maps the pack's programs from
// (KernelImageFs.host_file).
static KernelFsLayer open_pack(const char *path) {
    if (!strncmp(path, "http://", 7) || !strncmp(path, "https://", 8)) {
        char err[256] = {0};
        if (snapshot_http_imagefs_open(&worker.http_image, path, err, sizeof(err)))
            fail_setting("--root", err[0] ? err : "cannot open remote rootfs pack");
        worker.http_image.image.source_url = worker.spec->root_source;
        return (KernelFsLayer){kernel_indexfs_ops_of(&worker.http_image.image.index),
                               &worker.http_image.image.index,
                               kernel_imagefs_root(&worker.http_image.image)};
    }
    struct stat status;
    if (!worker.spec->handoff) worker.pack = open(path, O_RDONLY | O_CLOEXEC);
    if (worker.pack < 0 || fstat(worker.pack, &status) || !S_ISREG(status.st_mode) || !status.st_size)
        fail_setting("--root", "cannot open the rootfs pack");
    worker.pack_size = (size_t)status.st_size;
    worker.pack_bytes = mmap(NULL, worker.pack_size, PROT_READ, MAP_PRIVATE, worker.pack, 0);
    if (worker.pack_bytes == MAP_FAILED) fail_setting("--root", "cannot map the rootfs pack");
    if (kernel_imagefs_init(&worker.image, worker.pack_bytes, worker.pack_size)) fail_setting("--root", "not a rootfs pack");
    worker.image.pinned = worker.spec->handoff;
    if (worker.image.pinned && worker.pack_hash[0]) {
        memcpy(worker.image.snapshot_identity, worker.pack_hash, sizeof(worker.pack_hash));
        worker.image.has_snapshot_identity = 1;
    }
    worker.image.host_file = worker.pack;
    worker.image.source_url = worker.spec->root_source;
    return (KernelFsLayer){kernel_indexfs_ops_of(&worker.image.index), &worker.image.index, kernel_imagefs_root(&worker.image)};
}

static void darwin_upper_chown(int upper, const char *path, uint32_t uid, uint32_t gid) {
    int dfd = openat(upper, path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0) return;
    // Keep host st_uid == getuid() so dir_fs.c applies the user.vmia.owner xattr!
    const uint32_t owner[4] = {1u, uid, gid, 0u};
    (void)syscall(SYS_fsetxattr, dfd, "user.vmia.owner", owner, sizeof(owner), 0);
    close(dfd);
}

static int darwin_upper_mkdir(int upper, const char *path, mode_t mode) {
    if (mkdirat(upper, path, mode) && errno != EEXIST) return -1;
    (void)fchmodat(upper, path, mode, 0);
    return 0;
}

static int darwin_upper_marker(int upper, const char *path) {
    int fd = openat(upper, path, O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
    return fd < 0 || close(fd) ? -1 : 0;
}

static int darwin_upper_write(int upper, const char *path, const char *text) {
    int fd = openat(upper, path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return -1;
    size_t len = strlen(text);
    ssize_t n = write(fd, text, len);
    int err = close(fd);
    return (n != (ssize_t)len || err) ? -1 : 0;
}

static int darwin_valid_account(const char *name) {
    if (!name || !*name) return 0;
    for (const char *p = name; *p; ++p)
        if (*p == '/' || *p == '<' || *p == '>' || *p == '&' || (unsigned char)*p < 0x20) return 0;
    return 1;
}

static void darwin_xml_escape(char *dst, size_t cap, const char *src) {
    size_t out = 0;
    for (const char *p = src ? src : ""; *p && out + 6 < cap; ++p) {
        if (*p == '&') { memcpy(dst + out, "&amp;", 5); out += 5; }
        else if (*p == '<') { memcpy(dst + out, "&lt;", 4); out += 4; }
        else if (*p == '>') { memcpy(dst + out, "&gt;", 4); out += 4; }
        else dst[out++] = *p;
    }
    dst[out] = '\0';
}

static void prepare_darwin_upper_dir(const char *root_path, const char *upper_path) {
    if (!root_path || !*root_path || !upper_path || !*upper_path) return;
    char probe[PATH_MAX];
    if (snprintf(probe, sizeof(probe), "%s/sbin/launchd", root_path) >= (int)sizeof(probe)) return;
    if (access(probe, F_OK) != 0) return;

    int upper = open(upper_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (upper < 0) return;

    // Mirror runtime/host/darwin/rootfs.c:prepare_darwin_upper() so launchd, opendirectoryd,
    // logind, loginwindow, securityd, and trustd find their expected writable directories and
    // dslocal records on a Linux host.
    const char *dirs[] = {
        "Applications",
        "Library",
        "private", "private/var", "private/var/empty", "private/var/db", "private/var/db/timezone",
        "private/var/folders", "private/var/root", "private/var/root/Library",
        "private/var/root/Library/Preferences", "private/var/root/Library/Caches",
        "private/var/folders/zz",
        "private/var/folders/zz/zyxvpxvq6csfxvn_n0000000000000",
        "private/var/db/mds", "private/var/db/mds/system",
        "private/var/db/ConfigurationProfiles",
        "private/var/db/ConfigurationProfiles/Settings",
        "private/var/db/ConfigurationProfiles/Store",
        "private/var/protected", "private/var/protected/trustd",
        "private/var/db/diagnostics", "private/var/db/uuidtext",
        "System", "System/Library", "System/Library/FeatureFlags",
        "System/Library/FeatureFlags/Domain",
        "System/Library/SystemConfiguration",
        "System/Volumes", "System/Volumes/Hardware",
        "System/Volumes/Hardware/MobileActivation",
    };
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); ++i)
        (void)darwin_upper_mkdir(upper, dirs[i], 0755);
    // macOS /Library/Caches is 01777 (drwxrwxrwt) and com.apple.iconservices.store is owned by
    // _iconservices (uid 240, gid 80 admin) so iconservicesd can write .isdata icon caches for Dock/Finder.
    (void)darwin_upper_mkdir(upper, "Library/Caches", 01777);
    (void)darwin_upper_mkdir(upper, "Library/Caches/com.apple.iconservices.store", 0755);
    darwin_upper_chown(upper, "Library/Caches/com.apple.iconservices.store", 240u, 80u);
    // Mark first-boot setup complete so loginwindow launches SecurityAgent directly instead of
    // waiting for Setup Assistant on a clean rootfs.
    (void)darwin_upper_marker(upper, "private/var/db/.AppleSetupDone");
    // Hide libmalloc.plist (SecureAllocator_SystemWide / xzone_malloc) on 4 KiB Linux hosts so
    // endpointsecurityd and other daemons don't fault in _xzm_segment_group_alloc_segment.
    (void)darwin_upper_marker(upper, "System/Library/FeatureFlags/Domain/.wh.libmalloc.plist");
    // Hide hardware network SystemConfiguration bundles (IPMonitor/IPConfiguration/etc.) on Linux
    // so configd serves SCDynamicStore cleanly without faulting on macOS PF_ROUTE ioctls.
    (void)darwin_upper_marker(upper, "System/Library/SystemConfiguration/.wh..wh..opq");
    (void)darwin_upper_mkdir(upper, "private/var/folders/zz/zyxvpxvq6csfxvn_n0000000000000/T", 0700);
    (void)darwin_upper_mkdir(upper, "private/var/folders/zz/zyxvpxvq6csfxvn_n0000000000000/T/com.apple.opendirectoryd", 0700);
    // Pre-create _windowserver (88:88), _securityagent (92:92), and _trustd (282:282) user dirs
    // in /var/folders/zz so WindowServer, SecurityAgent, and trustd initialize immediately on boot.
    static const struct { const char *hash; uint32_t uid, gid; } var_users[] = {
        {"zyxvpxvq6csfxvn_n00000b000002r", 88u, 88u},   // _windowserver
        {"zyxvpxvq6csfxvn_n00000bh00002w", 92u, 92u},   // _securityagent
        {"zyxvpxvq6csfxvn_n000013800008t", 282u, 282u}, // _trustd
        {"zyxvpxvq6csfxvn_n00001ym0000gn", 501u, 20u},  // vmia (uid 501, gid 20)
    };
    for (size_t i = 0; i < sizeof(var_users) / sizeof(var_users[0]); ++i) {
        char base[128], sub[140];
        snprintf(base, sizeof(base), "private/var/folders/zz/%s", var_users[i].hash);
        (void)darwin_upper_mkdir(upper, base, 0755);
        darwin_upper_chown(upper, base, var_users[i].uid, var_users[i].gid);
        static const struct { const char *name; mode_t mode; } subs[] = {
            {"0", 0755}, {"C", 0700}, {"T", 0700},
        };
        for (size_t j = 0; j < sizeof(subs) / sizeof(subs[0]); ++j) {
            snprintf(sub, sizeof(sub), "%s/%s", base, subs[j].name);
            (void)darwin_upper_mkdir(upper, sub, subs[j].mode);
            darwin_upper_chown(upper, sub, var_users[i].uid, var_users[i].gid);
        }
    }
    (void)darwin_upper_mkdir(upper, "private/var/protected/trustd/private", 0755);
    (void)darwin_upper_mkdir(upper, "private/var/protected/trustd/SupplementalsAssets", 0755);
    darwin_upper_chown(upper, "private/var/protected/trustd", 282u, 282u);
    darwin_upper_chown(upper, "private/var/protected/trustd/private", 282u, 282u);
    darwin_upper_chown(upper, "private/var/protected/trustd/SupplementalsAssets", 282u, 282u);
    (void)darwin_upper_mkdir(upper, "private/var/protected/sfanalytics", 0777);

    const char *opq[] = {
        "private/var/folders/.wh..wh..opq",
        "private/var/root/.wh..wh..opq",
        "private/var/db/mds/system/.wh..wh..opq",
        "private/var/protected/trustd/.wh..wh..opq",
        "private/var/protected/sfanalytics/.wh..wh..opq",
        "private/var/db/diagnostics/.wh..wh..opq",
        "private/var/db/uuidtext/.wh..wh..opq",
        "System/Volumes/Hardware/MobileActivation/.wh..wh..opq",
    };
    for (size_t i = 0; i < sizeof(opq) / sizeof(opq[0]); ++i)
        (void)darwin_upper_marker(upper, opq[i]);

    if (faccessat(upper, "private/var/db/dslocal/nodes/Default/.wh..wh..opq", F_OK, 0) != 0) {
        const char *ds_dirs[] = {
            "private/var/db/dslocal", "private/var/db/dslocal/nodes",
            "private/var/db/dslocal/nodes/Default",
            "private/var/db/dslocal/nodes/Default/users",
            "private/var/db/dslocal/nodes/Default/groups",
            "private/var/db/dslocal/nodes/Default/aliases",
            "private/var/db/dslocal/nodes/Default/computergroups",
            "private/var/db/dslocal/nodes/Default/computers",
            "private/var/db/dslocal/nodes/Default/config",
            "private/var/db/dslocal/nodes/Default/networks",
            "private/var/db/dslocal/nodes/Default/sharepoints",
        };
        for (size_t i = 0; i < sizeof(ds_dirs) / sizeof(ds_dirs[0]); ++i)
            (void)darwin_upper_mkdir(upper, ds_dirs[i], 0755);
        (void)darwin_upper_marker(upper, "private/var/db/dslocal/nodes/Default/.wh..wh..opq");

        // Project /private/etc/passwd into dslocal users.
        char ppath[PATH_MAX];
        if (snprintf(ppath, sizeof(ppath), "%s/private/etc/passwd", root_path) < (int)sizeof(ppath)) {
            FILE *fp = fopen(ppath, "r");
            if (fp) {
                char line[1024];
                while (fgets(line, sizeof(line), fp)) {
                    size_t n = strlen(line);
                    while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = '\0';
                    if (!*line || *line == '#') continue;
                    char *f[7] = {0}, *p = line;
                    int nf = 0;
                    while (nf < 7) {
                        f[nf++] = p;
                        char *c = strchr(p, ':');
                        if (!c) break;
                        *c = '\0';
                        p = c + 1;
                    }
                    if (nf == 7 && darwin_valid_account(f[0])) {
                        char dst[256], rn[256], body[1536];
                        uint32_t uid_u = (uint32_t)strtol(f[2], NULL, 10);
                        darwin_xml_escape(rn, sizeof(rn), f[4]);
                        snprintf(dst, sizeof(dst), "private/var/db/dslocal/nodes/Default/users/%s.plist", f[0]);
                        snprintf(body, sizeof(body),
                                 "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                                 "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
                                 "<plist version=\"1.0\">\n<dict>\n"
                                 "  <key>name</key><array><string>%s</string></array>\n"
                                 "  <key>uid</key><array><string>%s</string></array>\n"
                                 "  <key>gid</key><array><string>%s</string></array>\n"
                                 "  <key>home</key><array><string>%s</string></array>\n"
                                 "  <key>shell</key><array><string>%s</string></array>\n"
                                 "  <key>realname</key><array><string>%s</string></array>\n"
                                 "%s"
                                 "  <key>generateduid</key><array><string>FFFFEEEE-DDDD-CCCC-BBBB-AAAA%08X</string></array>\n"
                                 "</dict>\n</plist>\n",
                                 f[0], f[2], f[3], f[5], f[6], rn,
                                 uid_u < 500u ? "  <key>IsHidden</key><array><string>1</string></array>\n" : "",
                                 uid_u);
                        (void)darwin_upper_write(upper, dst, body);
                    }
                }
                (void)fclose(fp);
            }
        }
        // Seed standard loginable console user vmia (uid 501, gid 20, password "vmia").
        static const char user501[] =
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
            "<plist version=\"1.0\">\n<dict>\n"
            "  <key>name</key><array><string>vmia</string></array>\n"
            "  <key>uid</key><array><string>501</string></array>\n"
            "  <key>gid</key><array><string>20</string></array>\n"
            "  <key>home</key><array><string>/Users/vmia</string></array>\n"
            "  <key>shell</key><array><string>/bin/zsh</string></array>\n"
            "  <key>realname</key><array><string>VMIA User</string></array>\n"
            "  <key>passwd</key><array><string>********</string></array>\n"
            "  <key>authentication_authority</key><array><string>;ShadowHash;HASHLIST:&lt;SALTED-SHA512-PBKDF2&gt;</string></array>\n"
            "  <key>ShadowHashData</key><array><data>\n"
            "YnBsaXN0MDDRAQJfEBRTQUxURUQtU0hBNTEyLVBCS0RGMtMDBAUGBwhXZW50cm9weVppdGVyYXRp\n"
            "b25zVHNhbHRPEICLzwWV9gVRUBmVaF813VpxjCsjwC/TvlvEb4TRqZ+PfDcMO/uk2MyYdUeeEPWq\n"
            "m/0+ye9k/P0YMIFrf1S3rd4t1IB9n2LJoC5qQKmyO/gWzFc/5ApCmsFmt5b30md2Dw3t0LBrUP6v\n"
            "TWbaKvlhys0lYsPoXhTYtbYdBE3MTNH2uBED6E8QIBEiM0RVZneIESIzRFVmd4gRIjNEVWZ3iBEi\n"
            "M0RVZneICAsiKTE8QcTHAAAAAAAAAQEAAAAAAAAACQAAAAAAAAAAAAAAAAAAAOo=\n"
            "  </data></array>\n"
            "  <key>generateduid</key><array><string>FFFFEEEE-DDDD-CCCC-BBBB-AAAA000001F5</string></array>\n"
            "</dict>\n</plist>\n";
        (void)darwin_upper_write(upper, "private/var/db/dslocal/nodes/Default/users/vmia.plist", user501);
        const char *u501_dirs[] = {
            "Users", "Users/vmia", "Users/vmia/Desktop", "Users/vmia/Documents", "Users/vmia/Downloads",
            "Users/vmia/Movies", "Users/vmia/Music", "Users/vmia/Pictures", "Users/vmia/Public",
            "Users/vmia/Library", "Users/vmia/Library/Preferences", "Users/vmia/Library/Preferences/ByHost",
            "Users/vmia/Library/Caches", "Users/vmia/Library/Application Support",
        };
        for (size_t i = 0; i < sizeof(u501_dirs) / sizeof(u501_dirs[0]); ++i) {
            (void)darwin_upper_mkdir(upper, u501_dirs[i], 0755);
            if (i > 0) darwin_upper_chown(upper, u501_dirs[i], 501u, 20u);
        }
        // Stamp the synthetic user's loginwindow.plist with the guest rootfs OS/build version
        // (matching sysadminctl/Setup Assistant) so loginwindow does not run 37 legacy OS-upgrade
        // UserAccountUpdater migration plugins on a newly provisioned user account.
        if (snprintf(ppath, sizeof(ppath), "%s/System/Library/CoreServices/SystemVersion.plist", root_path) < (int)sizeof(ppath)) {
            FILE *sv = fopen(ppath, "r");
            if (sv) {
                char svbuf[2048];
                size_t svn = fread(svbuf, 1, sizeof(svbuf) - 1, sv);
                svbuf[svn] = '\0';
                (void)fclose(sv);
                char os_ver[32] = {0}, os_bld[32] = {0};
                const char *pv = strstr(svbuf, "<key>ProductVersion</key>");
                if (pv) {
                    const char *s1 = strstr(pv, "<string>");
                    const char *s2 = s1 ? strstr(s1 + 8, "</string>") : NULL;
                    if (s1 && s2 && (size_t)(s2 - (s1 + 8)) < sizeof(os_ver))
                        memcpy(os_ver, s1 + 8, (size_t)(s2 - (s1 + 8)));
                }
                const char *pb = strstr(svbuf, "<key>ProductBuildVersion</key>");
                if (pb) {
                    const char *s1 = strstr(pb, "<string>");
                    const char *s2 = s1 ? strstr(s1 + 8, "</string>") : NULL;
                    if (s1 && s2 && (size_t)(s2 - (s1 + 8)) < sizeof(os_bld))
                        memcpy(os_bld, s1 + 8, (size_t)(s2 - (s1 + 8)));
                }
                if (os_ver[0] && os_bld[0]) {
                    unsigned vmaj = 0, vmin = 0, vpat = 0;
                    if (sscanf(os_ver, "%u.%u.%u", &vmaj, &vmin, &vpat) >= 1) {
                        uint32_t sys_num = ((vmaj & 0xffu) << 24) | ((vmin & 0xffu) << 16) | ((vpat & 0xffu) << 8);
                        unsigned bmaj = 0, bmin = 0;
                        char blet = 'A';
                        if (sscanf(os_bld, "%u%c%u", &bmaj, &blet, &bmin) >= 2) {
                            uint32_t bld_num = ((bmaj & 0xffu) << 21) | (((unsigned)(blet >= 'A' ? blet - 'A' : 0) & 0x1fu) << 16) | ((bmin & 0x7ffu) << 5);
                            char lw_plist[1024];
                            int lw_n = snprintf(lw_plist, sizeof(lw_plist),
                                     "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                                     "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
                                     "<plist version=\"1.0\">\n<dict>\n"
                                     "  <key>SystemVersionStampAsNumber</key><integer>%u</integer>\n"
                                     "  <key>SystemVersionStampAsString</key><string>%s</string>\n"
                                     "  <key>BuildVersionStampAsNumber</key><integer>%u</integer>\n"
                                     "  <key>BuildVersionStampAsString</key><string>%s</string>\n"
                                     "</dict>\n</plist>\n",
                                     sys_num, os_ver, bld_num, os_bld);
                            if (lw_n > 0 && (size_t)lw_n < sizeof(lw_plist) &&
                                darwin_upper_write(upper, "Users/vmia/Library/Preferences/loginwindow.plist", lw_plist) == 0)
                                darwin_upper_chown(upper, "Users/vmia/Library/Preferences/loginwindow.plist", 501u, 20u);
                        }
                    }
                }
            }
        }
        // /private/tmp must be world-writable with sticky bit (1777) for uid 501 GUI agents.
        (void)fchmodat(upper, "private/tmp", 01777, 0);

        // Project /private/etc/group into dslocal groups.
        if (snprintf(ppath, sizeof(ppath), "%s/private/etc/group", root_path) < (int)sizeof(ppath)) {
            FILE *fp = fopen(ppath, "r");
            if (fp) {
                char line[1024];
                while (fgets(line, sizeof(line), fp)) {
                    size_t n = strlen(line);
                    while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = '\0';
                    if (!*line || *line == '#') continue;
                    char *f[4] = {0}, *p = line;
                    int nf = 0;
                    while (nf < 4) {
                        f[nf++] = p;
                        char *c = strchr(p, ':');
                        if (!c) break;
                        *c = '\0';
                        p = c + 1;
                    }
                    if (nf >= 3 && darwin_valid_account(f[0])) {
                        char dst[256], body[1536];
                        uint32_t gid_u = (uint32_t)strtol(f[2], NULL, 10);
                        snprintf(dst, sizeof(dst), "private/var/db/dslocal/nodes/Default/groups/%s.plist", f[0]);
                        snprintf(body, sizeof(body),
                                 "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                                 "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
                                 "<plist version=\"1.0\">\n<dict>\n"
                                 "  <key>name</key><array><string>%s</string></array>\n"
                                 "  <key>gid</key><array><string>%s</string></array>\n"
                                 "  <key>generateduid</key><array><string>ABCDEFAB-CDEF-ABCD-EFAB-CDEF%08X</string></array>\n"
                                 "</dict>\n</plist>\n",
                                 f[0], f[2], gid_u);
                        (void)darwin_upper_write(upper, dst, body);
                    }
                }
                (void)fclose(fp);
            }
        }
        static const char kdc_plist[] =
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
            "<plist version=\"1.0\">\n<dict>\n"
            "  <key>generateduid</key><array><string>FFFFEEEE-DDDD-CCCC-BBBB-AAAA00004B44</string></array>\n"
            "  <key>name</key><array><string>KerberosKDC</string></array>\n"
            "  <key>realname</key><array><string>LKDC:SHA1.0123456789ABCDEF0123456789ABCDEF01234567</string></array>\n"
            "</dict>\n</plist>\n";
        (void)darwin_upper_write(upper, "private/var/db/dslocal/nodes/Default/config/KerberosKDC.plist", kdc_plist);
    }
    close(upper);
}

static KernelFsLayer open_volume(struct WorkerVolume *volume) {
    int error = linux_cloudfs_mount(volume->cloudfs, processes(), &kernel_block_hooks);
    if (error) fail_setting("-v", "cannot open the volume's files");
    DirFs *directory = linux_cloudfs_fs(volume->cloudfs);
    kernel_hostfs_init(&volume->host, linux_cloudfs_lower(), directory, dir_fs_root(directory), &worker.instance.instance,
                       &kernel_block_hooks);
    if (!worker.instance.instance.workspace.status)
        worker.instance.instance.workspace = linux_cloudfs_workspace(volume->cloudfs);
    return (KernelFsLayer){kernel_hostfs_ops(&volume->host), &volume->host, dir_fs_root(directory)};
}

// The guest's mount table (core/fs/mount_plan.h): its root (a host directory, a rootfs pack, or
// nothing), --upper over it, the -v directories, and the host's /dev below the kernel's.
static void mount_file_systems(WorkerProcess *self) {
    const RunSpec *spec = worker.spec;
    KernelFiles *files = &self->kernel_files;
    if (kernel_files_init(files, &self->files, LINUX_GUEST_MACHINE, &kernel_block_hooks))
        fail("cannot allocate the filesystem context");
    KernelMountPlan plan = {0};
    switch (spec->root_kind) {
    case RUN_ROOT_DIRECTORY:
        plan.root = open_directory(&spec->root, "--root", &worker.root, &worker.root_host, &worker.root_index,
                                   &plan.root_flags);
        plan.root_is_host = 1;
        break;
    case RUN_ROOT_PACK:
        // The pack is never written: its changes go to --upper, or to a tmpfs of the instance's but
        // with :ro, where the pack alone is the root.
        plan.root = open_pack(spec->root.host);
        plan.root_flags = KERNEL_MOUNT_READ_ONLY;
        if (!spec->root.read_only) plan.upper = KERNEL_MOUNT_UPPER_TMPFS;
        break;
    default: // the empty root (run_spec_check let only that through): a tmpfs of the instance's
        plan.upper = KERNEL_MOUNT_UPPER_TMPFS;
        break;
    }
    if (spec->upper) {
        if (spec->root_kind == RUN_ROOT_DIRECTORY)
            prepare_darwin_upper_dir(spec->root.host, spec->upper);
        if (dir_fs_init(&worker.upper, spec->upper, &kernel_block_hooks))
            fail_setting("--upper", "cannot open the host directory");
        // The instance changes its upper layer, and nothing else does.
        worker.upper.cache = KERNEL_FS_CACHE_TRUST;
        kernel_hostfs_init(&worker.upper_host, &dir_fs_hostfs, &worker.upper, dir_fs_root(&worker.upper),
                           &worker.instance.instance, &kernel_block_hooks);
        plan.upper = KERNEL_MOUNT_UPPER_DIR;
        plan.upper_dir = (KernelFsLayer){kernel_hostfs_ops(&worker.upper_host), &worker.upper_host,
                                         dir_fs_root(&worker.upper)};
    }
    KernelMountPlanDir *dirs = spec->mount_count ? calloc(spec->mount_count, sizeof(*dirs)) : NULL;
    if (spec->mount_count && !dirs) fail("cannot allocate the mounts");
    for (size_t i = 0; i < spec->mount_count; ++i) {
        const RunMount *mount = &spec->mounts[i];
        struct WorkerVolume *volume = &worker.volumes[i];
        dirs[i].path = mount->guest;
        if (volume->cloudfs) {
            dirs[i].layer = open_volume(volume);
            continue;
        }
        dirs[i].layer = open_directory(mount, "-v", &volume->directory, &volume->host, &volume->index, &dirs[i].flags);
    }
    plan.dirs = dirs;
    plan.dir_count = spec->mount_count;
    // Below the kernel's /dev, the host's.
    if (dir_fs_init(&worker.devices, "/dev", &kernel_block_hooks)) fail("cannot open the host's /dev");
    worker.host_devices = (KernelMount){
        .prefix = "/dev", .ops = &dir_fs_ops, .fs = &worker.devices, .root = dir_fs_root(&worker.devices)};
    plan.devices = &worker.host_devices;
    const KernelMountProcess process = {LINUX_GUEST_MACHINE, &self->space.memory, &self->files, process_id, parent_process_id};
    const char *failed = kernel_mount_table_build(&worker.mounts, &plan, files, &process, &worker.instance.instance);
    free(dirs);
    if (failed) fail(failed);
    worker.mounts.vfs.dev.open_terminal = open_terminal;
    give_serial_ports();
    // core/ applies the guest's umask to what the guest creates.
    umask(0);
    char directory[KERNEL_PATH_MAX];
    if (spec->root_kind == RUN_ROOT_DIRECTORY && !worker.root.confined && getcwd(directory, sizeof(directory)))
        kernel_files_chdir(files, directory);
}

// The text of a DNS rules file (--dns rules:FILE); fails the worker when it cannot be read.
static char *read_dns_rules(const char *path) {
    FILE *file = fopen(path, "rb");
    char *text = file ? malloc(KERNEL_DNS_RULES_FILE_MAX + 1) : NULL;
    size_t size = text ? fread(text, 1, KERNEL_DNS_RULES_FILE_MAX + 1, file) : 0;
    const char *wrong = !text || ferror(file) ? strerror(errno) : kernel_dns_rules_file_wrong(text, size);
    if (file) (void)fclose(file);
    if (wrong) {
        fprintf(stderr, "vmia: --dns: cannot read the rules file %s: %s\n", path, wrong);
        _exit(EXIT_WORKER_FAILURE);
    }
    assert(text && size <= KERNEL_DNS_RULES_FILE_MAX); // or kernel_dns_rules_file_wrong said what is wrong
    text[size] = 0;
    return text;
}

// --egress says where the guest's network traffic goes (kernel_egress_parse); without it, it goes
// directly. The setting may hold a proxy's credentials, so its text is wiped from the worker's
// memory, which is also where its command line is.
//
// --dns is the DNS rules (kernel_egress_set_dns, core/net/dns.h), or rules:FILE for a file of
// them; without it, the egress setting's default (kernel_egress_set_dns). fake-ip's names go in the instance's table,
// which every worker of the instance shares (open_process_table).
static void configure_egress(void) {
    char *spec = (char *)worker.spec->egress;
    const char *dns = worker.spec->dns;
    const char *path = dns ? kernel_dns_rules_file(dns) : NULL;
    char *rules = path ? read_dns_rules(path) : NULL;
    int dns_err = 0;
    unsigned line = 0;
    const char *message = kernel_egress_setup(&worker.egress, spec, rules ? rules : dns,
                                              worker.instance.instance.dns_map, worker.instance.instance.dns_cache,
                                              worker.instance.instance.dial != NULL, &dns_err, &line);
    free(rules);
    if (spec) memset(spec, 0, strlen(spec));
    if (message) {
        if (!dns_err) fail_setting("--egress", message);
        if (line) fprintf(stderr, "vmia: --dns%s%s, line %u: %s\n", path ? " " : "", path ? path : "", line, message);
        else fprintf(stderr, "vmia: --dns: %s\n", message);
        _exit(EXIT_WORKER_FAILURE);
    }
    worker.instance.instance.egress = kernel_egress_of(&worker.egress);
    // With nowhere to go, the guest's sockets are no host sockets (host/posix/host_net_offline.h):
    // the sandbox of --egress deny lets the worker make none (refactor/45-sandbox.md), and the
    // loopback is core's own (refactor/10-network.md, "No network on the host").
    if (posix_host_net_set_offline(!kernel_egress_reaches_outside(&worker.egress))) fail("out of memory");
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

static void show_cpu(KernelProcess *process);

// The engine's settings (x86_shadow_configure): its instruction policy from --insn-policy,
// and the CPU the guest is shown (abi/cpu_model.h) from --cpu: without it the best named baseline
// the host has whole, which is one that can be snapshot and resumed on another machine. CPUID, XGETBV, the auxiliary vector and /proc/cpuinfo all show
// the CPU, and a named baseline is the guest's instruction set: the engine raises SIGILL for what
// it lacks, and emulates what of it the host lacks where it can (arch/x86_64/insn_isa.h). A
// restored process is shown the CPU its snapshot recorded instead (restore_snapshot).
static void configure_engine(KernelProcess *process, LinuxEngineConfig *config, int restore) {
#if defined(__aarch64__)
    if (worker.spec->insn_policy) fail("--insn-policy sets the x86-64 engine's policy");
    int baseline = (!restore && worker.spec->cpu) ? guest_cpu_baseline_parse(GUEST_AARCH64, worker.spec->cpu)
                                                  : (int)guest_cpu_default_baseline(GUEST_AARCH64);
    if (baseline < 0) fail("unknown CPU baseline");
    const char *message = guest_isa_choose(&aarch64_isa_translator, (GuestCpuBaseline)baseline, &config->cpu,
                                           &config->isa, NULL);
    if (message) fail(message);
    worker.cpu = config->cpu;
#else
    const char *x86_cpu = restore ? NULL : worker.spec->cpu;
    if (x86_cpu && guest_cpu_baseline_parse(GUEST_X86_64, x86_cpu) < 0 &&
        guest_cpu_baseline_parse(GUEST_AARCH64, x86_cpu) >= 0) {
        // Deferred until ELF machine inspection when `--cpu armv8-*` targets an AArch64 guest ELF.
        x86_cpu = NULL;
    }
    const char *message = x86_shadow_configure(worker.spec->insn_policy, x86_cpu,
                                               &config->insn_policy, &worker.cpu);
    if (message) fail(message);
#endif
    show_cpu(process);
}

#if !defined(__aarch64__)
// ---- AArch64 code on the threads of an x86-64 process (--isa aarch64) ----------------------------
//
// refactor/60-native-bridge.md. The process is the shadow engine's: its threads, its signals, its
// address space's ExecHooks. A thread that asks for it (VMIA_ISA_RUN, core/fs/isa_dev.h) runs AArch64
// code on the executor above, inside the ioctl, and comes back to the shadow engine when the code
// leaves (hvc, a forwarded svc, a fault) or a signal wants the thread.

// What --isa aarch64 gives the instance, before its first process forks anything: the device
// (Instance.isa), the CPU the AArch64 code is shown (the default AArch64 model, as an AArch64
// instance's processes), and the executor's pool with what an earlier instance kept of it
// (linux_cross_engine_name named the file), which every worker forked from here on shares.
static void isa_start(const RunSpec *spec) {
    if (!spec->isa) return;
    const char *error = guest_cpu_model_init(&worker.isa_cpu, GUEST_AARCH64, guest_cpu_default_baseline(GUEST_AARCH64),
                                             NULL, NULL);
    if (error) fail_setting("--isa", error);
    GuestCpuAux aux;
    guest_cpu_auxv(&worker.isa_cpu, &aux);
    const GuestAbi *abi = &guest_abi_aarch64_4k;
    worker.isa = (KernelIsa){.isas = VMIA_ISA_AARCH64, .machine = GUEST_X86_64, .hwcap = aux.hwcap, .hwcap2 = aux.hwcap2,
                             .min_signal_stack = (uint32_t)aux.minsigstksz, .restart_kind = abi->restart_kind};
    worker.instance.instance.isa = &worker.isa;
    linux_cross_executor_init(processes());
}

// The AArch64 half of `self`, an x86-64 process of an instance with the device: beside the engine,
// which stays the backend of the address space (the stores into guest memory are its to see), it
// hears of every change of the space (exec_hooks_also), from the process's first instruction on, so
// that what it knows when a thread first runs AArch64 code is the whole of it. `forked`: the space is
// a copy of another's (a guest process made in this host process), whose shared views this half did
// not see mapped: any file may have one.
static void isa_open(WorkerProcess *self, int forked) {
    if (!worker.instance.instance.isa || self->process.machine != GUEST_X86_64 || self->isa) return;
    LinuxCrossSpace *esp = linux_cross_space_new(&self->space);
    if (!esp) fail("no memory for the AArch64 executor's address space");
    CrossSpace *shared = linux_cross_space_shared(esp);
    shared->shared_unknown = forked;
    self->isa = esp;
    exec_hooks_also(&self->space.memory, &cross_exec_hooks, shared);
}

static void isa_close(WorkerProcess *self) {
    if (!self->isa) return;
    exec_hooks_also(&self->space.memory, NULL, NULL);
    linux_cross_space_free(self->isa);
    self->isa = NULL;
}

static void isa_thread_free(WorkerThread *thread) {
    linux_cross_thread_free(thread->isa);
    thread->isa = NULL;
}

// execve: nothing of the old program counts, and the thread's executor (its translations, its
// registers) goes with it; a new one comes with the new program's first VMIA_ISA_RUN.
static void isa_exec(WorkerProcess *self, WorkerThread *thread) {
    isa_thread_free(thread);
    if (self->isa) cross_space_exec(linux_cross_space_shared(self->isa));
}

// The ioctl of `thread` took a VMIA_ISA_RUN (handle_syscall), and returned 0 holding its locks: the
// thread runs the AArch64 code from the state the request gave, and the ioctl ends when the code
// leaves, with the state where it left. `call` is the ioctl, its registers the thread's own, which
// wait as in any call that blocks: a signal's frame goes on them, at the ioctl's end, never on the
// AArch64 state. Between slices the thread is at a safe point of its own: asked out (a kick), ending,
// or with a signal to take, it leaves as for a signal.
static void isa_run(LinuxGuestThread *thread, GuestSyscall *call) {
    WorkerThread *self = worker_thread(thread);
    KernelTask *task = &self->task;
    WorkerProcess *proc = worker_process(task->process);
    KernelIsaThread *isa = task->isa;
    kernel_isa_begin(task);
    kernel_lock_release(task);
    LinuxCrossThread *jt = self->isa;
    if (!jt && proc->isa) jt = self->isa = linux_cross_thread_new(proc->isa, &worker.isa_cpu);
    KernelGuestFault fault = {0};
    int faulted = 0;
    if (jt) {
        CrossThread *core = linux_cross_thread_core(jt);
        void *cpu = cross_thread_cpu(core);
        uint32_t reason = VMIA_ISA_EXIT_SIGNAL, info = 0;
        uint64_t address = 0;
        cross_aarch64_isa_load(cpu, &isa->run);
        while (!atomic_load(&thread->interrupted) && !task->exiting && !task->seccomp_trap.ssi_signo &&
               !atomic_load_explicit(&task->process->freezing, memory_order_acquire) && !kernel_signal_deliverable(task)) {
            uint64_t budget = proc->live_threads > 1 ? 256u : 1024u;
            IrExit ex;
            uint64_t nr = 0;
            uint64_t call_args[6] = {0};
            kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
            int rc = cross_thread_run_slice(core, budget, &ex, &nr, call_args, &fault);
            kernel_lock_release(task);
            linux_cross_thread_ran(jt);
            if (rc != 0) {
                fprintf(stderr, "vmia: AArch64 IR JIT execution failed\n");
                exit_thread(thread, EXIT_WORKER_FAILURE);
            }
            if (ex.kind == IR_EXIT_JUMP) continue;
            if (ex.kind == IR_EXIT_SYSCALL) {
                int64_t value = 0;
                int how = kernel_isa_syscall(&thread_host, task, nr, call_args, &value);
                if (how == KERNEL_ISA_FORWARDED) {
                    reason = VMIA_ISA_EXIT_SYSCALL;
                    address = nr;
                    break;
                }
                cross_thread_call_returned(core, value);
                if (how == KERNEL_ISA_INTERRUPTED) break; // as for a signal: which, decides how it goes on
                continue;
            }
            if (cross_aarch64_hvc(cpu, &ex, &info)) {
                reason = VMIA_ISA_EXIT_HVC;
                break;
            }
            reason = VMIA_ISA_EXIT_FAULT;
            info = ((uint32_t)fault.signal & 0xffffu) | ((uint32_t)fault.code & 0xffffu) << 16;
            address = fault.address;
            faulted = 1;
            break;
        }
        cross_aarch64_isa_save(cpu, &isa->run);
        kernel_isa_exit(task, reason, info, address);
    }
    kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
    int64_t result = kernel_isa_end(task, jt ? 0 : -LINUX_ENOMEM);
    kernel_thread_syscall_end(&thread_host, task, call, (GuestSyscallResult){.value = result});
    kernel_isa_settled(task);
    // The instruction's signal, as Linux raises it: onto the thread's own registers, after the ioctl
    // returned 0 into them; a handler that returns comes back to the ioctl's caller.
    if (faulted && !result) safe_point(thread, call->regs, &fault);
}
#else
static void isa_open(WorkerProcess *self, int forked) { (void)self, (void)forked; }
static void isa_close(WorkerProcess *self) { (void)self; }
static void isa_exec(WorkerProcess *self, WorkerThread *thread) { (void)self, (void)thread; }
static void isa_thread_free(WorkerThread *thread) { (void)thread; }
#endif

// The engine: the shadow engine, or with --debug interp the IR's interpreter (refactor/37-ir.md),
// for the programs of the host's own machine (engine_of).
static const LinuxEngine *chosen_engine(void) {
#if defined(__aarch64__)
    return &linux_shadow_engine;
#else
    return debug_option("interp") ? &linux_interp_engine : &linux_shadow_engine;
#endif
}

// The engine of `self`'s program, one of `program`: the host's own, or the cross engine.
static const LinuxEngine *engine_of(const WorkerProcess *self, GuestMachine program) {
#if defined(__aarch64__)
    (void)self;
    return program == GUEST_AARCH32 ? &linux_cross_engine : chosen_engine();
#else
    (void)program;
    return self->process.machine == GUEST_AARCH64 ? &linux_cross_engine : chosen_engine();
#endif
}

// Starts the engine, and its engine of the process's memory, before the guest does.
static const LinuxEngine *start_engine(WorkerProcess *self, GuestMachine program, const LinuxEngineConfig *config) {
    const LinuxEngine *engine = engine_of(self, program);
    worker.engine_config = *config;
    const char *error = engine->init(config);
    if (!error) error = engine->open(&self->space, &self->engine);
    if (error) fail(error);
    return engine;
}

// What the auxiliary vector, /proc/cpuinfo and the signal frames show of worker.cpu.
static void show_cpu(KernelProcess *process) {
    if (kernel_signal_set_cpu(process, &worker.cpu)) fail("the guest's CPU has no signal frame layout");
    guest_cpu_auxv(&worker.cpu, &worker.cpu_aux);
    guest_cpu_features_text(&worker.cpu, worker.cpu_features, sizeof(worker.cpu_features));
    worker.mounts.vfs.proc.cpu_features = worker.cpu_features;
    worker.mounts.vfs.proc.cpu = &worker.cpu;
}

// ---- Snapshots (core/snapshot/snapshot.h, refactor/11-snapshot.md) ----------------------------------------
//
// Taking one: the command "snapshot" on the instance's control channel (core/instance/control.h,
// `vmia snapshot NAME FILE`) stops every guest thread where it reaches the kernel
// (kernel_signal_freeze; the threads park in handle_syscall and safe_point), sends the snapshot to
// the client, which writes it to FILE.partial and renames it FILE once it is whole, and lets the
// threads go on; "snapshot-exit" ends the process instead, with status 0, once the client has
// published the file. A snapshot that cannot be taken says why to the client, and the process goes
// on. Restoring one: `vmia restore FILE` continues the process in this worker, with its pid and
// tids, and with the worker's standard streams, root directory (--root, and --upper for an
// overlay root, which the snapshot records as its layers) and host CPU in place of the ones it
// was taken with.

// The instruction set the engines hold the guest to (X86InsnPolicy.isa), which a snapshot records.
static GuestIsaPolicy guest_isa;

static int untouched_pages(void *host, uint64_t start, uint64_t size, unsigned char *map) {
    WorkerProcess *self = host;
    return linux_memory_untouched(&self->space, start, size, map);
}

static void thread_state(void *host, KernelTask *task, KernelSnapshotThread *out) {
    (void)host;
    LinuxGuestThread *thread = &task_thread(task)->guest;
    uint64_t bases[2];
    worker.engine->thread_bases(thread, 0, bases); // the thread is stopped: its state holds still
    out->tls = bases[0];
    out->gs_base = bases[1];
    out->clear_child_tid = thread->clear_child_tid;
}

static uint64_t linux_description_key(const GuestFdResource *file) {
    return posix_snapshot_description_key(file);
}

typedef struct {
    WorkerProcess *leader;
    KernelTask *control_task;
    Instance *inst;
    WorkerProcess *inproc[SNAPSHOT_SESSION_LIMIT];
    KernelTask inproc_ctrl[SNAPSHOT_SESSION_LIMIT];
    unsigned inproc_count;
    int same_cpu, mappable;
} LinuxSessionSaveCtx;

static int linux_extra_save_cb(void *host, SnapshotWriter *out) {
    (void)host;
    if (!worker.gui) return 0;
    KernelSnapshotDevice gui_dev = linux_gui_snapshot_device(worker.gui);
    if (!gui_dev.save) return 0;
    KernelSnapshotDevices devs;
    kernel_snapshot_devices_init(&devs);
    int err = kernel_snapshot_devices_add(&devs, &gui_dev);
    if (!err) err = kernel_snapshot_devices_save(&devs, out);
    kernel_snapshot_devices_destroy(&devs);
    return err;
}

static int linux_extra_section_cb(KernelSnapshotRestore *restore, uint32_t type, uint32_t flags,
                                  SnapshotReader *in) {
    (void)restore;
    (void)flags;
    if (type != SNAPSHOT_DEVICE || !in->size) return 0;
    return kernel_snapshot_device_inbox_push(&worker.dev_inbox, in);
}

static int linux_restore_devices(WorkerProcess *self, KernelSnapshotRestore *restore) {
    if (!worker.dev_inbox.count) return 0;
    if (!worker.gui && kernel_snapshot_device_inbox_has_type(&worker.dev_inbox, "display.wayland")) {
        char why[160] = "cannot initialize headless display";
        const RunGui headless = {.display = "headless", .wayland = true};
        worker.gui = linux_gui_start(&headless, &worker.instance.instance, &self->kernel_files,
                                     debug_option("wayland") != NULL, NULL, why, sizeof(why));
    }
    KernelSnapshotDevices devs;
    kernel_snapshot_devices_init(&devs);
    int err = 0;
    if (worker.gui) {
        KernelSnapshotDevice gui_dev = linux_gui_snapshot_device(worker.gui);
        if (gui_dev.restore) err = kernel_snapshot_devices_add(&devs, &gui_dev);
    }
    if (!err) {
        err = kernel_snapshot_device_inbox_restore_all(&worker.dev_inbox, &devs, &self->kernel_files,
                                                       &restore->objects, restore->message,
                                                       sizeof(restore->message));
    }
    kernel_snapshot_devices_destroy(&devs);
    kernel_snapshot_device_inbox_destroy(&worker.dev_inbox);
    return err;
}

static int linux_mapped_file(void *host, const GuestRegion *region, char *path, size_t cap) {
    const WorkerProcess *self = host;
    const LinuxSnapshotMapping *mapping = self->snapshot_mappings;
    while (mapping && !kernel_object_same(mapping->object, region->object)) mapping = mapping->next;
    if (!mapping) return -LINUX_ENOTSUP;
    size_t length = strlen(mapping->path) + 1;
    if (length > cap) return -LINUX_ENAMETOOLONG;
    memcpy(path, mapping->path, length);
    return 0;
}

static int64_t linux_mapped_file_handle(const GuestFdResource *file, KernelObjectId object) {
    const GuestFdResource *host = guest_resource_host_file(file);
    int fd = host_file_fd(host);
    if (fd < 0) return -LINUX_ENODEV;
    int flags = fcntl(fd, F_GETFL);
    int error = flags < 0 ? -linux_errno_from_posix(errno) : host_file_prepare_mapping(host, (flags & O_ACCMODE) == O_RDWR);
    if (error) return error;
    remember_snapshot_mapping(worker.restoring_process, file, object);
    return fd;
}

static void linux_restore_mapped_code(const GuestFdResource *file, uint64_t start, uint64_t size, uint64_t offset,
                                      unsigned permissions) {
    WorkerProcess *self = worker.restoring_process;
    if (!self || !size || (permissions & (GUEST_EXEC | GUEST_WRITE)) != GUEST_EXEC) return;
    const GuestFdResource *host = guest_resource_host_file(file);
    ShadowFileIdentity identity;
    if (!mapped_code_identity(host, &identity)) return;
    if (self->restored_code_files.count == self->restored_code_files.cap) {
        size_t cap = self->restored_code_files.cap ? self->restored_code_files.cap * 2 : 16;
        void *next = realloc(self->restored_code_files.items, cap * sizeof(*self->restored_code_files.items));
        if (!next) return;
        self->restored_code_files.items = next;
        self->restored_code_files.cap = cap;
    }
    self->restored_code_files.items[self->restored_code_files.count++] =
        (LinuxRestoredCodeFile){.start = start, .size = size, .offset = offset, .file = identity};
}

static int linux_capture_process(LinuxSessionSaveCtx *ctx, unsigned index, SnapshotMemberRole role,
                                 int (*emit)(void *, const void *, size_t), void *context,
                                 char *err_msg, size_t err_cap) {
    WorkerProcess *self = ctx->inproc_count > 1 ? ctx->inproc[index] : ctx->leader;
    KernelTask *ctrl = ctx->inproc_count > 1 ? &ctx->inproc_ctrl[index] : ctx->control_task;
    MmSpace space = linux_memory_view(&self->space);
    KernelSnapshotSave save = {
        .process = &self->process, .files = &self->kernel_files, .memory = &space,
        .brk_start = self->space.brk_start, .brk = self->space.brk, .cpu = &worker.cpu,
        .isa = &guest_isa, .same_cpu_only = ctx->same_cpu,
        .proc = &worker.mounts.vfs.proc, .untouched = untouched_pages, .host = self,
        .thread_state = thread_state, .mapped_file = linux_mapped_file, .session_member = role,
        .description_key = role == SNAPSHOT_STANDALONE ? NULL : linux_description_key,
        .extra_save = (role != SNAPSHOT_SESSION_PEER && worker.gui) ? linux_extra_save_cb : NULL,
        .personality = &kernel_darwin_snapshot,
        .compress_blocks = !ctx->mappable, .mappable = ctx->mappable};
    SnapshotWriter writer;
    snapshot_writer_init(&writer, emit, context);
    int err = kernel_snapshot_capture(ctrl, &save, &writer);
    snapshot_writer_release(&writer);
    if (err) snprintf(err_msg, err_cap, "%s", save.message[0] ? save.message : "member capture failed");
    return err;
}

static int linux_capture_member_cb(void *host, unsigned index, uint32_t pid, SnapshotMemberRole role,
                                   SnapshotBuffer *out_buf, char *err_msg, size_t err_cap) {
    (void)pid;
    LinuxSessionSaveCtx *ctx = host;
    if (index == 0 || ctx->inproc_count > 1)
        return linux_capture_process(ctx, index, role, snapshot_collect, out_buf, err_msg, err_cap);
    return posix_snapshot_leader_fetch_peer(ctx->inst, index, out_buf, err_msg, err_cap);
}

// Only sessions need complete member images to deduplicate their shared objects.
static int linux_emit_snapshot(LinuxSessionSaveCtx *ctx, const uint32_t *pids, unsigned count,
                               int (*emit)(void *, const void *, size_t), void *context,
                               char *message, size_t capacity) {
    if (count == 1)
        return linux_capture_process(ctx, 0, SNAPSHOT_STANDALONE, emit, context, message, capacity);
    if (ctx->mappable) {
        snprintf(message, capacity, "a mappable snapshot is of one process, and the instance has %u", count);
        return -LINUX_ENOTSUP;
    }
    const KernelSnapshotSessionSaveOps ops = {.capture_member = linux_capture_member_cb};
    return kernel_snapshot_session_save(emit, context, pids, count, &ops, ctx, message, capacity);
}

static void linux_peer_before_freeze(void *opaque, KernelProcess *process) {
    (void)opaque, (void)process;
    linux_darwin_quiesce(NULL, 1);
}

static void linux_peer_after_resume(void *opaque, KernelProcess *process) {
    (void)opaque, (void)process;
    linux_darwin_quiesce(NULL, 0);
}

static void linux_peer_after_freeze(void *opaque, KernelProcess *process) {
    (void)opaque;
    kernel_signal_receive_children(processes(), process, NULL);
}

static const char *linux_peer_prepare(void *opaque, KernelSnapshotSave *save, MmSpace *memory) {
    WorkerProcess *self = opaque;
    *memory = linux_memory_view(&self->space);
    save->process = &self->process;
    save->files = &self->kernel_files;
    save->memory = memory;
    save->brk_start = self->space.brk_start;
    save->brk = self->space.brk;
    save->cpu = &worker.cpu;
    save->isa = &guest_isa;
    save->proc = &worker.mounts.vfs.proc;
    save->untouched = untouched_pages;
    save->host = self;
    save->thread_state = thread_state;
    save->mapped_file = linux_mapped_file;
    save->description_key = linux_description_key;
    save->personality = &kernel_darwin_snapshot;
    save->compress_blocks = 1;
    return NULL;
}

static void *linux_peer_checkpoint_main(void *arg) {
    WorkerProcess *self = arg;
    const PosixSnapshotPeerOps ops = {
        .before_freeze = linux_peer_before_freeze,
        .after_resume = linux_peer_after_resume,
        .after_freeze = linux_peer_after_freeze,
        .prepare = linux_peer_prepare,
    };
    posix_snapshot_peer_serve(&self->process, &ops, self);
    return NULL;
}

static void start_linux_peer_checkpoint_watcher(WorkerProcess *self) {
    if (worker.multi || !self || !self->process.instance || !self->process.instance->snapshot_coord) return;
    pthread_t th;
    pthread_attr_t attr;
    if (pthread_attr_init(&attr)) return;
    pthread_attr_setstacksize(&attr, 4u << 20);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    (void)pthread_create(&th, &attr, linux_peer_checkpoint_main, self);
    pthread_attr_destroy(&attr);
}

// ControlHost.take: stops the process (and any peer host processes via KernelSnapshotCoord) and
// writes its standalone or SNAPSHOT_SESSION image through `emit`.
// Keeps what the files of every cloudfs= volume are now, as the memory about to be saved knows them: every
// guest thread of the instance is stopped. The snapshot's mount records name what was kept.
static int save_cloudfs(char *message, size_t capacity) {
    for (size_t i = 0; i < worker.spec->mount_count; ++i) {
        LinuxCloudfs *volume = worker.volumes[i].cloudfs;
        char why[256] = "";
        int error = volume ? linux_cloudfs_template(volume, why, sizeof(why)) : 0;
        if (!error) continue;
        snprintf(message, capacity, "cannot keep the files at %s: %s", worker.spec->mounts[i].guest, why);
        return error;
    }
    return 0;
}

static int capture_instance(void *host, int same_cpu, int mappable,
                            int (*emit)(void *context, const void *data, size_t size), void *context, char *message,
                            size_t capacity) {
    if (mappable && (wasm32_guest_is_active() || worker.multi)) {
        snprintf(message, capacity, "a mappable snapshot is of a process in a host process of its own");
        return -LINUX_ENOTSUP;
    }
    if (wasm32_guest_is_active()) {
        return wasm32_guest_take_snapshot(emit, context, message, capacity);
    }
    WorkerProcess *self = host;
    KernelTask *control_task = &self->control_task;
    if (kernel_camera_generation(self->process.instance)) {
        snprintf(message, capacity, "unplug the camera before taking a snapshot");
        return -LINUX_EBUSY;
    }
    if (worker.multi) {
        LinuxSessionSaveCtx *ctx = calloc(1, sizeof(*ctx));
        if (!ctx) return -LINUX_ENOMEM;
        ctx->leader = self;
        ctx->control_task = control_task;
        ctx->same_cpu = same_cpu;
        uint32_t pids[SNAPSHOT_SESSION_LIMIT] = {0};
        ctx->inproc[0] = self;
        ctx->inproc_ctrl[0] = *control_task;
        pids[0] = (uint32_t)self->process.pid;
        ctx->inproc_count = 1;
        for (KernelProcess *kp = worker.inprocess_storage.set.first; kp; kp = kp->set_next) {
            if (kp == &self->process || !kp->tasks) continue;
            if (ctx->inproc_count >= SNAPSHOT_SESSION_LIMIT) {
                free(ctx);
                snprintf(message, capacity, "the instance has more than %u live processes",
                         (unsigned)SNAPSHOT_SESSION_LIMIT);
                return -LINUX_ENOSPC;
            }
            ctx->inproc[ctx->inproc_count] = worker_process(kp);
            ctx->inproc_ctrl[ctx->inproc_count] = (KernelTask){.process = kp};
            pids[ctx->inproc_count++] = (uint32_t)kp->pid;
        }
        for (unsigned i = 0; i < ctx->inproc_count; ++i) {
            kernel_snapshot_freeze(&ctx->inproc_ctrl[i]);
            kernel_signal_receive_children(processes(), &ctx->inproc[i]->process, NULL);
        }
        *control_task = ctx->inproc_ctrl[0];
        int err = linux_emit_snapshot(ctx, pids, ctx->inproc_count, emit, context, message, capacity);
        for (unsigned i = 1; i < ctx->inproc_count; ++i) kernel_snapshot_resume(&ctx->inproc_ctrl[i]);
        free(ctx);
        return err;
    }

    Instance *inst = self->process.instance;
    KernelSnapshotCoord *coord = inst ? inst->snapshot_coord : NULL;
    posix_snapshot_debug_hold(inst, self->process.pid);
    linux_darwin_quiesce(NULL, 1);
    kernel_snapshot_freeze(control_task);
    kernel_signal_receive_children(processes(), &self->process, NULL);

    // The processes saved are those the instance has once this one is frozen (refactor/11-snapshot.md,
    // "会话快照模型"): a child it forked before is in the table by now, and alone it forks no more.
    // Listed before the freeze, a child forked in between was no member, and a standalone
    // capture refused it as "another process".
    uint32_t pids[SNAPSHOT_SESSION_LIMIT] = {0};
    unsigned count = 1;
    pids[0] = (uint32_t)self->process.pid;
    if (inst && inst->processes && posix_snapshot_collect_live_pids(inst, self->process.pid, pids, &count)) {
        snprintf(message, capacity, "the instance has more than %u live processes", (unsigned)SNAPSHOT_SESSION_LIMIT);
        return -LINUX_ENOSPC;
    }

    int multi = count > 1 && coord && inst->fetch_handle;
    int error = 0;
    if (multi) {
        error = posix_snapshot_leader_freeze(inst, same_cpu, pids, count, message, capacity);
    }
    if (!error) error = save_cloudfs(message, capacity);
    if (multi) {
        if (!error) error = posix_snapshot_leader_capture(inst, message, capacity);
        // The freeze barrier may have admitted new children or removed exited peers.
        count = coord->member_count;
        for (unsigned i = 0; i < count; ++i) pids[i] = (uint32_t)coord->members[i].pid;
    }

    if (!error) {
        LinuxSessionSaveCtx *ctx = calloc(1, sizeof(*ctx));
        if (!ctx) {
            error = -LINUX_ENOMEM;
        } else {
            ctx->leader = self;
            ctx->control_task = control_task;
            ctx->inst = inst;
            ctx->same_cpu = same_cpu;
            ctx->mappable = mappable;
            error = linux_emit_snapshot(ctx, pids, count, emit, context, message, capacity);
            free(ctx);
        }
    }
    if (error && multi) posix_snapshot_leader_abort(inst, count);
    return error;
}

static int take_snapshot(void *host, int same_cpu, int (*emit)(void *context, const void *data, size_t size),
                         void *context, char *message, size_t capacity) {
    return capture_instance(host, same_cpu, 0, emit, context, message, capacity);
}

static int take_mappable_snapshot(void *host, int same_cpu, int (*emit)(void *context, const void *data, size_t size),
                                  void *context, char *message, size_t capacity) {
    return capture_instance(host, same_cpu, 1, emit, context, message, capacity);
}

// ControlHost.resume: lets the stopped process(es) go on, or ends them once published.
static void resume_snapshot(void *host, int end) {
    if (wasm32_guest_is_active()) {
        if (end) {
            posix_control_release(&worker.control.name);
            wasm32_guest_resume_snapshot(1);
            _exit(0);
        }
        wasm32_guest_resume_snapshot(0);
        return;
    }
    WorkerProcess *self = host;
    Instance *inst = self->process.instance;
    KernelSnapshotCoord *coord = inst ? inst->snapshot_coord : NULL;
    int multi = coord && coord->member_count > 0 &&
                atomic_load_explicit(&coord->state, memory_order_acquire) != SNAPSHOT_COORD_IDLE;
    if (end) {
        if (multi) posix_snapshot_leader_commit(inst);
        posix_control_release(&worker.control.name); // the in-process broker's name (take_name)
        _exit(0);
    }
    if (multi) posix_snapshot_leader_abort(inst, coord->member_count);
    kernel_snapshot_resume(&self->control_task);
    linux_darwin_quiesce(NULL, 0);
}

// ControlHost.keep: `stop` ends the instance as SIGKILL ends pid 1, which keeps the translations
// the instance shared first, as its exit would.
static void keep_on_stop(void *host) {
    (void)host;
    keep_translations();
}

// ControlHost.stop where the broker is in-process: the instance ends as the broker process ends it,
// as SIGKILL ends pid 1. The client has its answer.
static void stop_instance(void *host) {
    (void)host;
    posix_control_release(&worker.control.name);
    _exit(137);
}

// ControlHost.stop in the first process, which the broker hands `stop` (host/linux/broker.c,
// carry_out_control): pid 1 ends as SIGKILL ends it, and the broker ends the instance with it as
// ever. The client has its answer.
static void stop_first(void *host) {
    (void)host;
    linux_signal_self(SIGKILL);
    _exit(137);
}

static int other_command(void *host, const char *command, char *message, size_t capacity) {
    WorkerProcess *self = host;
    if (!strncmp(command, "pointer ", 8)) {
        unsigned x = 0, y = 0, buttons = 0;
        if (sscanf(command + 8, "%u %u %u", &x, &y, &buttons) != 3 ||
            x > DARWIN_HID_POINTER_AXIS_MAX || y > DARWIN_HID_POINTER_AXIS_MAX ||
            ((buttons & 0xffu) & ~DARWIN_HID_POINTER_BUTTONS))
            return -LINUX_EINVAL;
        KernelDarwinShared *dshared = kernel_darwin_shared(self->process.instance);
        if (!dshared) return -LINUX_ENOENT;
        uint64_t report = (uint64_t)x | ((uint64_t)y << 16) | ((uint64_t)(buttons & 0xffffffu) << 32);
        atomic_store(&dshared->pointer, report);
        KernelDarwinDevices *devices = &dshared->devices;
        uint64_t next = atomic_load(&devices->pointer_sequence) + 1;
        atomic_store(&devices->pointer_reports[next % KERNEL_DARWIN_POINTER_HISTORY], report);
        atomic_store(&devices->pointer_sequence, next);
        return 0;
    }
    if (!strncmp(command, "keyboard ", 9)) {
        unsigned long long report = 0;
        if (sscanf(command + 9, "%llx", &report) != 1) return -LINUX_EINVAL;
        KernelDarwinShared *dshared = kernel_darwin_shared(self->process.instance);
        if (!dshared) return -LINUX_ENOENT;
        atomic_store(&dshared->keyboard, (uint64_t)report);
        return 0;
    }
    int attach = !strcmp(command, "camera-attach");
    if (!attach && strcmp(command, "camera-detach")) return -LINUX_EINVAL;
    int error = kernel_camera_set(self->process.instance, attach);
    if (error) snprintf(message, capacity, "cannot %s the simulated camera: %s", attach ? "attach" : "detach", strerror(-error));
    return error;
}

// exec (ControlHost.exec): one more process, with no parent in the instance, which the zygote
// starts and answers the client for when it ends (host/linux/zygote.h). The request is only checked
// here; what the process cannot do (its program, its directory) it says on the client's standard
// error, and ends with EXIT_WORKER_FAILURE, as the first process does.
static int exec_command(void *host, const ControlStream *stream, char *message, size_t capacity) {
    (void)host;
    // Several guest processes in this host process have no zygote (exec_inprocess).
    if (worker.multi) {
        snprintf(message, capacity, "exec is not available in a guest window (--debug window)");
        return -LINUX_ENOSYS;
    }
    int client = *(const int *)stream->stream;
    void *request;
    size_t size;
    PosixControlCommand command; // the streams, which a guest's fork meanwhile must not keep
    posix_control_hold(&command);
    int error = posix_control_take_request(client, &request, &size, &command);
    if (error) {
        posix_control_let_go(&command);
        snprintf(message, capacity, "cannot read the request (%d)", error);
        return error;
    }
    // Its pid, before it starts.
    int32_t pid = kernel_process_admit_outside(processes(), request, size, message, capacity);
    if (pid < 0) error = pid;
    if (!error) {
        int64_t started = linux_zygote_spawn(pid, request, size, command.streams, client);
        if (started < 0) {
            kernel_ptable_discard(processes(), pid);
            snprintf(message, capacity, "cannot start the process: %s", strerror(-(int)started));
            error = (int)started;
        }
    }
    posix_control_let_go(&command);
    free(request);
    return error;
}

// The control thread: carries out the commands of the instance's control channel that the broker
// hands this process, the first of the instance, one at a time (`stop` too, which the broker
// carries out itself should this process not end in time). It takes no signal: the guest's go to
// its own threads.
static void *control_main(void *argument) {
    WorkerProcess *self = argument;
    int pair = self->control;
    kernel_current = &self->control_task; // what the waits it makes let go of (HostThread.wait_signal)
    const ControlHost host = {take_snapshot, resume_snapshot, stop_first, other_command, self, exec_command, keep_on_stop,
                              take_mappable_snapshot};
    for (;;) {
        PosixControlCommand command; // the client's connection, which a guest's fork meanwhile must not keep
        char line[CONTROL_LINE_BYTES];
        posix_control_hold(&command);
        int gone = posix_control_take(pair, &command, line);
        if (!gone) {
            ControlStream stream = posix_control_stream(&command.client);
            kernel_control_serve_command(&stream, line, &host);
        }
        posix_control_let_go(&command);
        if (gone) return NULL;
    }
}

// An instance with a name takes the name before it has any process: the broker answers at it
// (host/linux/broker.h).
static void take_name(void) {
    const RunSpec *spec = worker.spec;
    if (!spec->name) return;
    char message[256];
    if (posix_control_listen(spec->state_dir, spec->name, &worker.control.name, message, sizeof(message)))
        fail_setting("--name", message);
}

// Where the broker is in-process, the control thread answers at the name itself
// (refactor/13-broker.md, section 13.2): each client on a thread of its own, which takes its command
// line, so that one that says nothing is in nobody's way (it is let go after a while), and carries
// it out with the whole of kernel_control_serve_command, `stop` included, one command at a time.
typedef struct {
    WorkerProcess *process;
    int client;
} ControlClient;

static void *control_client_main(void *argument) {
    static pthread_mutex_t serving = PTHREAD_MUTEX_INITIALIZER;
    ControlClient client = *(ControlClient *)argument;
    free(argument);
    WorkerProcess *self = client.process;
    const ControlHost host = {take_snapshot, resume_snapshot, stop_instance, other_command, self, exec_command, keep_on_stop,
                              take_mappable_snapshot};
    struct timeval patience = {.tv_sec = 30}, forever = {0};
    setsockopt(client.client, SOL_SOCKET, SO_RCVTIMEO, &patience, sizeof(patience));
    ControlStream stream = posix_control_stream(&client.client);
    char line[CONTROL_LINE_BYTES];
    if (!kernel_control_read_command(&stream, line)) {
        setsockopt(client.client, SOL_SOCKET, SO_RCVTIMEO, &forever, sizeof(forever));
        pthread_mutex_lock(&serving);
        kernel_current = &self->control_task; // what the waits it makes let go of (HostThread.wait_signal)
        kernel_control_serve_command(&stream, line, &host);
        kernel_current = NULL;
        pthread_mutex_unlock(&serving);
    }
    close(client.client);
    return NULL;
}

static void *control_listen_main(void *argument) {
    WorkerProcess *self = argument;
    for (;;) {
        int fd = posix_control_accept(worker.control.name.listener);
        if (fd < 0) {
            if (errno == EINTR || errno == ECONNABORTED || errno == EAGAIN) continue;
            if (errno != EMFILE && errno != ENFILE) return NULL;
            const struct timespec later = {.tv_nsec = 10 * 1000 * 1000}; // until a descriptor is free
            nanosleep(&later, NULL);
            continue;
        }
        ControlClient *client = malloc(sizeof(*client));
        pthread_attr_t attributes;
        pthread_t thread;
        int error = !client || pthread_attr_init(&attributes);
        if (!error) {
            *client = (ControlClient){self, fd};
            pthread_attr_setstacksize(&attributes, 4u << 20);
            pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
            error = pthread_create(&thread, &attributes, control_client_main, client);
            pthread_attr_destroy(&attributes);
        }
        if (error) {
            free(client);
            close(fd);
        }
    }
}

// The instance's first process takes the commands the broker hands it, or, with the broker
// in-process, those of the name it holds.
static void start_control(WorkerProcess *self) {
    if (self->restored_peer) return;
    void *(*serve)(void *) = control_main;
    self->control = linux_broker_control();
    if (worker.multi && worker.control.name.listener >= 0) serve = control_listen_main;
    else if (self->control < 0) return;
    sigset_t all, previous;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &previous);
    pthread_t thread;
    pthread_attr_t attr;
    int error = pthread_attr_init(&attr);
    if (!error) {
        pthread_attr_setstacksize(&attr, 4u << 20);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        error = pthread_create(&thread, &attr, serve, self);
        pthread_attr_destroy(&attr);
    }
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    if (error) fail("cannot start the control thread");
}

static int restore_thread(KernelSnapshotRestore *restore, const KernelSnapshotThreadRecord *record, KernelTask **task) {
    WorkerProcess *self = restore->host;
    if (record->tls >= self->space.high || record->gs_base >= self->space.high) return -LINUX_EINVAL;
    WorkerThread **threads = realloc(self->restoring.threads, (self->restoring.count + 1) * sizeof(*threads));
    if (!threads) return -LINUX_ENOMEM;
    self->restoring.threads = threads;
    WorkerThread *thread = self->restoring.count ? calloc(1, sizeof(*thread)) : &self->main_thread;
    unsigned char *regs = malloc(record->regs_size ? record->regs_size : 1);
    if (!thread || !regs) {
        if (thread != &self->main_thread) free(thread);
        free(regs);
        return -LINUX_ENOMEM;
    }
    memcpy(regs, record->regs, record->regs_size);
    thread->restored = regs;
    thread->restored_size = record->regs_size;
    thread->guest.guest_fs = record->tls;
    thread->restored_gs = record->gs_base;
    thread->guest.clear_child_tid = record->clear_child_tid;
    thread->task = (KernelTask){.process = &self->process};
    threads[self->restoring.count++] = thread;
    *task = &thread->task;
    return 0;
}

// Restores the snapshot at `path` into the empty process, and shows and holds the guest to the CPU
// it recorded. --remap names the mounts that stand for the snapshot's whatever they are
// (KernelSnapshotRestore.remap, which takes them as one list separated by commas).
static int linux_restore_leader_ready(void *opaque, KernelSnapshotRestore *restore) {
    linux_reaper_watch(&worker.process_host);
    int error = linux_restore_devices(opaque, restore);
    if (!error && worker.spec && worker.spec->standby) error = handoff_exchange("READY\n", 6, 'G');
    return error;
}

static int snapshot_is_http(const char *path) {
    return strncmp(path, "http://", 7) == 0 || strncmp(path, "https://", 8) == 0;
}

static int snapshot_is_tcp(const char *path) {
    return strncmp(path, "tcp://", 6) == 0;
}

// The identity of the file `fd`, whose `status` this is, when its last change was settled before now
// (core/task/image.h, kernel_file_settled): 1 with it in *file, or 0.
static int snapshot_file_identity(int fd, const struct stat *status, ShadowFileIdentity *file) {
    struct timespec now;
    KernelStat seen;
    host_stat_to_kernel(status, &seen);
    if (clock_gettime(CLOCK_REALTIME, &now) ||
        !kernel_file_settled(&seen, (int64_t)now.tv_sec * 1000000000 + now.tv_nsec, host_file_fd_time_granularity(fd)))
        return 0;
    *file = file_identity(&seen);
    return 1;
}

// Returns 1 with the identity of the snapshot's file in *file when the restored process may share the
// translations of its code (share_restored_code): it is the instance's only one, and all of its
// memory came from that file, a settled one of this host.
static int restore_snapshot(WorkerProcess *self, const char *path, LinuxEngineConfig *config, ShadowFileIdentity *file) {
    int is_tcp = snapshot_is_tcp(path);
    int is_http = snapshot_is_http(path);
    int fd = -1;
    struct stat status = {0};
    void *data = MAP_FAILED;
    if (!is_http && !is_tcp) {
        fd = worker.restore_fd;
        worker.restore_fd = -1; // restore_snapshot owns it from here
        const char *why = NULL;
        if (fd < 0) why = strerror(worker.restore_errno ? worker.restore_errno : EBADF);
        else if (fstat(fd, &status)) why = strerror(errno);
        else if (!status.st_size) why = "the file is empty";
        else if ((data = mmap(NULL, (size_t)status.st_size, PROT_READ, MAP_PRIVATE, fd, 0)) == MAP_FAILED)
            why = strerror(errno);
        if (why) {
            // The path is the caller's, as given: a relative one is from the directory vmia was run in.
            fprintf(stderr, "vmia: cannot read the snapshot %s: %s\n", path, why);
            _exit(EXIT_WORKER_FAILURE);
        }
        if ((size_t)status.st_size >= 8 && wasm32_is_snapshot_magic((const uint8_t *)data, (size_t)status.st_size)) {
            install_standard_streams(self);
            if (kernel_process_start(&self->main_thread.task, getpid(), gettid(), NULL))
                fail("cannot enter the process table");
            start_control(self);
            char werr[256] = {0};
            int rc = wasm32_guest_restore(&self->main_thread.task, (const uint8_t *)data, (size_t)status.st_size,
                                          werr, sizeof(werr));
            munmap(data, (size_t)status.st_size);
            close(fd);
            if (rc == 125 && werr[0]) fprintf(stderr, "vmia: %s\n", werr);
            _exit(rc & 0xff);
        }
    }
    char *remap;
    if (run_spec_remap(worker.spec, &remap)) fail("cannot allocate the remapped mounts");
    GuestCpuModel host;
    if (guest_cpu_host(LINUX_GUEST_MACHINE, &host)) fail("cannot read the host CPU's features");
    MmSpace space = linux_memory_view(&self->space);
    int lazy_mode = worker.spec && worker.spec->restore_lazy;
    // A managed cut is already pinned locally. Fault it in on demand, as
    // on Windows and Darwin. There is no post-copy peer waiting for a drain.
    int background_fetch = !worker.spec || !worker.spec->handoff;

    // Probe for multi-process SNAPSHOT_SESSION before loading any guest memory.
    SnapshotSessionSource *sess_src = calloc(1, sizeof(*sess_src));
    if (!sess_src) fail("out of memory for session snapshot");
    int is_session = 0;
    if (is_tcp) {
        SnapshotPostCopySource *pc_src = calloc(1, sizeof(*pc_src));
        char pc_err[256] = {0};
        if (!pc_src || posix_postcopy_connect_tcp(path, &self->lazy_source, pc_src, pc_err, sizeof(pc_err)) < 0) { // NOLINT(bugprone-posix-return): host/posix/postcopy_tcp.h, not POSIX: -1 on failure
            fprintf(stderr, "vmia: %s\n", pc_err[0] ? pc_err : "cannot connect to postcopy server");
            _exit(EXIT_WORKER_FAILURE);
        }
        self->lazy_is_http = 0;
        is_session = snapshot_session_read_source(&self->lazy_source, sess_src);
    } else if (is_http) {
        int allow_http = strncmp(path, "http://", 7) == 0;
        if (snapshot_source_http_init(&self->lazy_source, &self->lazy_http, NULL, path, allow_http) < 0) {
            fprintf(stderr, "vmia: cannot open %s: %s\n", path,
                    self->lazy_http.last_error[0] ? self->lazy_http.last_error : "HTTP error");
            _exit(EXIT_WORKER_FAILURE);
        }
        self->lazy_is_http = 1;
        is_session = snapshot_session_read_source(&self->lazy_source, sess_src);
    } else {
        self->lazy_fd = fd;
        if (posix_snapshot_source_file_init(&self->lazy_source, &self->lazy_file, fd))
            fail("cannot open snapshot source");
        is_session = snapshot_session_read_source(&self->lazy_source, sess_src);
    }
    if (is_session < 0) {
        fprintf(stderr, "vmia: cannot restore %s: %s\n", path,
                is_session == -LINUX_ENOTSUP ? "unsupported snapshot format" : "invalid snapshot stream");
        _exit(EXIT_WORKER_FAILURE);
    }

    KernelSnapshotRestore restore = {
        .process = &self->process, .files = &self->kernel_files, .memory = &space, .proc = &worker.mounts.vfs.proc,
        .epolls = host_events_registry(), .block = &kernel_block_hooks, .host_cpu = &host,
        .translator = &LINUX_ISA_TRANSLATOR, .prefault_threads = !is_http && !is_tcp,
        .host_kinds = host_file_snapshot_kinds,
        .host_kind_count = sizeof(host_file_snapshot_kinds) / sizeof(host_file_snapshot_kinds[0]),
        .remap = remap, .thread = restore_thread, .host = self,
        .mapped_file_handle = linux_mapped_file_handle,
        .mapped_code = linux_restore_mapped_code,
        .extra_section = linux_extra_section_cb,
        .personality = &kernel_darwin_snapshot,
        .open_base_source = snapshot_http_open_base_source};
    worker.restoring_process = self;
    int error = 0;

    if (is_session == 1 && sess_src->session.members > 1) {
        Instance *inst = self->process.instance;
        KernelSnapshotCoord *coord = inst ? inst->snapshot_coord : NULL;
        if (!coord) fail("multi-process restore requires shared instance coordinator");
        unsigned member_count = sess_src->session.members;
        unsigned my_index = 0;
        // Fork N-1 clean peer host processes while single-threaded and before any guest mapping.
        for (unsigned i = 1; i < member_count; ++i) {
            pid_t child = fork();
            if (child < 0) fail("cannot fork peer process for multi-process snapshot restore");
            if (child == 0) {
                my_index = i;
                self->restored_peer = 1;
                linux_broker_control_discard();
                linux_broker_watch();
                linux_signals_forked(&self->signals);
                guest_vdso_clock_forked();
                kernel_local_instance_forked(&worker.instance);
                break;
            }
        }
        if (my_index > 0 && snapshot_coord_restore_wait_leader(coord, 15000, posix_snapshot_sleep_1ms) != 0)
            _exit(EXIT_WORKER_FAILURE);
        if (is_tcp && my_index > 0) {
            // Each forked child opens its own postcopy TCP connection so sockets aren't shared.
            SnapshotPostCopySource *pc_src = calloc(1, sizeof(*pc_src));
            char pc_err[256] = {0};
            if (!pc_src || posix_postcopy_connect_tcp(path, &self->lazy_source, pc_src, pc_err, sizeof(pc_err)) < 0) { // NOLINT(bugprone-posix-return): host/posix/postcopy_tcp.h, not POSIX: -1 on failure
                fprintf(stderr, "vmia: %s\n", pc_err[0] ? pc_err : "cannot connect to postcopy server");
                _exit(EXIT_WORKER_FAILURE);
            }
        }
        if (lazy_mode) {
            if (linux_snapshot_lazy_host_init(&self->lazy_host, &self->space.memory, &self->lazy_ops))
                fail("cannot initialize lazy session snapshot pager");
            snapshot_lazy_init(&self->lazy, &self->space.memory, &self->lazy_source, &self->lazy_ops,
                               &self->lazy_host, 0);
            if (is_tcp) {
                snapshot_lazy_set_on_drained(&self->lazy, snapshot_postcopy_on_drained, self->lazy_source.context);
            } else if (is_http) {
                (void)snapshot_lazy_set_primary_ref(&self->lazy, path, self->lazy_http.etag);
                snapshot_prefetch_sequential_init(&self->lazy_prefetch_state, UINT64_C(1) << 20, &self->lazy_prefetch);
                snapshot_lazy_set_policies(&self->lazy, &self->lazy_prefetch, NULL);
            }
            restore.lazy = &self->lazy;
        }
        SnapshotSessionMemberSpan span = sess_src->member_span[my_index];
        SnapshotSubSource sub;
        SnapshotSource member_src;
        snapshot_source_sub_init(&member_src, &sub, &self->lazy_source, span.offset, span.size);
        restore.session = &sess_src->session;
        restore.share_file = posix_snapshot_share_file;
        restore.required_pid = (int32_t)span.pid;
        restore.source_base = span.offset;
        error = kernel_snapshot_restore_source(&restore, &member_src);
        if (!error && lazy_mode && linux_snapshot_lazy_start(&self->lazy_host, &self->lazy, background_fetch))
            error = kernel_snapshot_fail(restore.message, sizeof(restore.message), -LINUX_EAGAIN,
                                         "cannot start lazy snapshot pager");
        if (!error && !self->restoring.count)
            error = kernel_snapshot_fail(restore.message, sizeof(restore.message), -LINUX_EINVAL,
                                         "the snapshot member has no thread");
        error = posix_snapshot_restore_member_barrier(inst, &restore, my_index, member_count, error,
                                                      linux_restore_leader_ready, self);
        if (!error && my_index > 0) {
            kernel_snapshot_restore_release(&restore);
            start_linux_peer_checkpoint_watcher(self);
        }
        if (error && my_index > 0) {
            fprintf(stderr, "vmia: peer %u (pid %d) restore failed (%d): %s\n",
                    my_index, (int)span.pid, error, restore.message);
            _exit(EXIT_WORKER_FAILURE);
        }
        snapshot_session_source_release(sess_src);
        free(sess_src);
        if (!error) {
            worker.cpu = restore.cpu;
#if defined(__aarch64__)
            config->cpu = restore.cpu;
            config->isa = restore.isa;
#else
            x86_insn_policy_set_cpu(&config->insn_policy, &worker.cpu, &restore.isa);
#endif
        }
        if (error) {
            fprintf(stderr, "vmia: cannot restore %s: %s\n", path, restore.message);
            _exit(EXIT_WORKER_FAILURE);
        }
        free(remap);
        if (data != MAP_FAILED) munmap(data, (size_t)status.st_size);
        if (!is_http && !lazy_mode && fd >= 0) close(fd);
        if (is_http && !lazy_mode) snapshot_source_http_destroy(&self->lazy_http);
        self->space.brk_start = restore.brk_start;
        self->space.brk = restore.brk;
        show_cpu(&self->process);
        return 0;
    }

    snapshot_session_source_release(sess_src);
    free(sess_src);

    if (is_tcp || is_http) {
        if (lazy_mode) {
            if (linux_snapshot_lazy_host_init(&self->lazy_host, &self->space.memory, &self->lazy_ops))
                fail("cannot initialize lazy snapshot restore");
            snapshot_lazy_init(&self->lazy, &self->space.memory, &self->lazy_source, &self->lazy_ops,
                               &self->lazy_host, 0);
            if (is_tcp) {
                snapshot_lazy_set_on_drained(&self->lazy, snapshot_postcopy_on_drained, self->lazy_source.context);
            } else if (is_http) {
                (void)snapshot_lazy_set_primary_ref(&self->lazy, path, self->lazy_http.etag);
                snapshot_prefetch_sequential_init(&self->lazy_prefetch_state, UINT64_C(1) << 20, &self->lazy_prefetch);
                snapshot_lazy_set_policies(&self->lazy, &self->lazy_prefetch, NULL);
            }
            restore.lazy = &self->lazy;
        }
        error = kernel_snapshot_restore_source(&restore, &self->lazy_source);
    } else {
        if (lazy_mode) {
            if (linux_snapshot_lazy_host_init(&self->lazy_host, &self->space.memory, &self->lazy_ops))
                fail("cannot initialize lazy snapshot restore");
            snapshot_lazy_init(&self->lazy, &self->space.memory, &self->lazy_source, &self->lazy_ops,
                               &self->lazy_host, 0);
            restore.lazy = &self->lazy;
        }
        const MmSource pages = {.host_file = fd, .length = (uint64_t)status.st_size};
        restore.pages_file = &pages;
        error = kernel_snapshot_restore(&restore, data, (size_t)status.st_size);
        restore.pages_file = NULL;
    }
    if (!error && lazy_mode && linux_snapshot_lazy_start(&self->lazy_host, &self->lazy, background_fetch))
        error = kernel_snapshot_fail(restore.message, sizeof(restore.message), -LINUX_EAGAIN,
                                     "cannot start lazy snapshot pager");
    if (!error && !self->restoring.count) error = kernel_snapshot_fail(restore.message, sizeof(restore.message), -LINUX_EINVAL,
                                                                 "the snapshot has no thread");
    worker.restoring_process = NULL;
    if (!error) error = linux_restore_devices(self, &restore);
    if (!error && self->restoring.count && worker.spec && worker.spec->standby)
        error = handoff_exchange("READY\n", 6, 'G');
    if (!error) {
        worker.cpu = restore.cpu;
#if defined(__aarch64__)
        config->cpu = restore.cpu;
        config->isa = restore.isa;
#else
        x86_insn_policy_set_cpu(&config->insn_policy, &worker.cpu, &restore.isa);
#endif
    }
    if (error) {
        fprintf(stderr, "vmia: cannot restore %s: %s\n", path, restore.message);
        _exit(EXIT_WORKER_FAILURE);
    }
    kernel_snapshot_restore_release(&restore);
    free(remap);
    int shares = data != MAP_FAILED && !lazy_mode && snapshot_file_identity(fd, &status, file);
    if (data != MAP_FAILED) munmap(data, (size_t)status.st_size);
    if (!is_http && !lazy_mode && fd >= 0) close(fd);
    if (is_http && !lazy_mode) snapshot_source_http_destroy(&self->lazy_http);
    self->space.brk_start = restore.brk_start;
    self->space.brk = restore.brk;
    show_cpu(&self->process);
    return shares;
}

// The code of a process restored from the snapshot `file`, which nothing has changed since: the
// engine shares its translations as those of a file's private mapping (mapped_code). Where the memory
// is says which bytes of the snapshot it has, so the address stands for the file's offset.
static void share_restored_code(WorkerProcess *self, const ShadowFileIdentity *file) {
    if (!worker.engine->mapped_file) return;
    const GuestMemory *memory = &self->space.memory;
    for (const GuestRegion *r = guest_region_overlapping(memory, 0, UINT64_MAX, NULL); r;
         r = guest_region_overlapping(memory, 0, UINT64_MAX, r))
        if ((r->permissions & (GUEST_EXEC | GUEST_WRITE | GUEST_SHARED)) == GUEST_EXEC)
            worker.engine->mapped_file(self->engine, r->start.value, r->size, r->start.value, file);
}

// Starts the restored threads; the first runs on this host thread once it calls run_thread. The
// process table learns their host identities.
static void start_restored_threads(WorkerProcess *self) {
    self->main_thread.guest.tid = (uint32_t)gettid();
    if (self->main_thread.task.comm[0]) prctl(PR_SET_NAME, self->main_thread.task.comm, 0, 0, 0);
    self->live_threads = 1;
    kernel_task_link(&self->main_thread.task);
    // The process, then its first thread here, which is not the process's own when that one ended.
    kernel_ptable_set_host(processes(), self->process.pid, getpid(), 0);
    kernel_ptable_set_host(processes(), self->main_thread.task.tid, getpid(), gettid());
    if (kernel_ptable_needs_child_receiver(processes(), self->process.pid) &&
        linux_signals_watch_children(&self->process))
        fail("cannot watch the restored worker's children");
    // Hold KSYS_LOCK_SIGNAL (mm read + signals mutex) until every restored thread is attached,
    // linked into process->tasks, and registered in ptable. mm-read lets shadow_restore()
    // take lock_engine() without deadlocking, while the signals mutex holds every restored
    // thread at run_on_dispatch_stack's KSYS_LOCK_SIGNAL barrier until all siblings are linked.
    kernel_lock_acquire(&self->main_thread.task, KSYS_LOCK_SIGNAL);
    for (size_t i = 1; i < self->restoring.count; ++i) {
        int32_t tid = self->restoring.threads[i]->task.tid;
        int64_t host = start_thread(self->restoring.threads[i]);
        if (host < 0) fail("cannot start a thread of the snapshot");
        kernel_ptable_set_host(processes(), tid, getpid(), host);
    }
    kernel_lock_release(&self->main_thread.task);
    free(self->restoring.threads);
    self->restoring.threads = NULL;
    receive_signals(&self->process);
}

#if !defined(__aarch64__)
// Whether this worker runs IA-32 programs (KernelProcess.compat, refactor/57-ia32.md): the shadow
// engine does, with the process's memory in the host's own address space (not a guest window).
static int runs_ia32(void) {
    return chosen_engine()->tls_area && worker.window.kind == WINDOW_SETTING_NONE;
}

// What this worker runs as compat programs (KernelProcess.compat): IA-32 ones on the shadow engine
// (runs_ia32), and AArch32 ones (refactor/58-aarch32.md) beside AArch64's, on the IR.
static GuestMachine detect_and_configure_guest_arch(WorkerProcess *self, const KernelExec *exec) {
    self->process.compat = (runs_ia32() ? KERNEL_COMPAT_I386 : 0) | KERNEL_COMPAT_AARCH32;
    if (exec && kernel_program_machine(&self->process, exec) == GUEST_I386) return GUEST_I386;
    GuestMachine elf_mach = GUEST_ANY;
    if (exec && darwin_macho_candidate(exec->contents.data, exec->contents.size)) elf_mach = GUEST_AARCH64;
    else if (exec && elf_machine(exec->contents.data, exec->contents.size, &elf_mach)) elf_mach = GUEST_ANY;
    if (elf_mach == GUEST_AARCH64 || elf_mach == GUEST_AARCH32) {
        char text[256];
        const char *error = cross_configure_process(&self->process, worker.spec ? worker.spec->cpu : NULL, &worker.cpu,
                                                    text, sizeof(text));
        if (error) fail(error);
        self->kernel_files.machine = GUEST_AARCH64;
        show_cpu(&self->process);
        return elf_mach;
    }
    if (worker.spec && worker.spec->cpu && strcmp(worker.spec->cpu, "host") != 0 &&
        guest_cpu_baseline_parse(GUEST_X86_64, worker.spec->cpu) < 0) {
        fail("unknown CPU baseline");
    }
    return LINUX_GUEST_MACHINE;
}
#else
// The machine of the first program: AArch64, or ARM (KernelProcess.compat, refactor/58-aarch32.md),
// whose pages are 4 KiB, as the host's then must be, and whose memory is in the host's own address
// space (not a guest window).
static GuestMachine detect_and_configure_guest_arch(WorkerProcess *self, const KernelExec *exec) {
    self->process.compat = !guest_abi_check_host_page(&guest_abi_aarch32, (size_t)sysconf(_SC_PAGESIZE)) &&
                                   worker.window.kind == WINDOW_SETTING_NONE
                               ? KERNEL_COMPAT_AARCH32 : 0;
    return exec && kernel_program_machine(&self->process, exec) == GUEST_AARCH32 ? GUEST_AARCH32 : LINUX_GUEST_MACHINE;
}
#endif

// A worker the zygote started (host/linux/zygote.h): guest process start->pid, the vfork child of an
// exec record (core/task/exec_record.h), which runs the record's program as its first, into `program`.
// Past the point of no return, a failure ends it with SIGSEGV, as Linux's execve.
static void start_record(WorkerProcess *self, const LinuxZygoteStart *start, LinuxProgram *program) {
    KernelTask *task = &self->main_thread.task;
    linux_broker_watch(); // the watch it inherited names the zygote
    linux_signals_forked(&self->signals);
    guest_vdso_clock_forked();
    kernel_local_instance_forked(&worker.instance);
    kernel_process_forked(task, start->pid, getpid(), gettid());
    for (int fd = 0; fd < 3; ++fd) guest_fd_close(&self->files, fd); // the first process's
    LinuxPreparedProgram *prepared = &self->current_program;
    int error = kernel_exec_record_adopt(start->record, start->size, task, &self->kernel_files, &host_file_handoff,
                                         start->handles, start->handle_count, &prepared->program.exec);
    kernel_files_after_fork(&self->kernel_files, 1);
    GuestMachine target_machine = LINUX_GUEST_MACHINE;
    if (!error) target_machine = detect_and_configure_guest_arch(self, &prepared->program.exec);
    if (!error) error = prepare_program(&self->kernel_files, target_machine, &prepared->program, NULL);
    kernel_current = task; // the credentials and AT_SECURE the auxiliary vector shows
    LinuxDarwinExecInfo dinfo = {0};
    if (!error) {
        darwin_arena(&self->space, &prepared->program);
        linux_capture_darwin_exec(&dinfo, &prepared->program);
    }
    if (!error)
        error = linux_program_install(&self->space, &worker.instance.instance, prepared, &worker.cpu_aux, program);
    if (!error) {
        program_installed(self, program);
        linux_activate_program(&self->process, task, program, &prepared->program.exec, &dinfo, 0);
    } else {
        linux_drop_darwin_exec(&dinfo);
    }
    kernel_current = NULL;
    if (error) linux_signals_die(SIGSEGV);
    free((void *)start->record);
    start_linux_peer_checkpoint_watcher(self);
}

// A worker the zygote started for vmia exec (exec_command): guest process start->pid, which has no
// parent in the instance, runs the request's program with the client's standard streams. What
// stops it from running it says on the client's standard error, which is the worker's too.
static void start_spawn(WorkerProcess *self, const LinuxZygoteStart *start, LinuxProgram *program) {
    KernelTask *task = &self->main_thread.task;
    linux_broker_watch(); // the watch it inherited names the zygote
    linux_signals_forked(&self->signals);
    guest_vdso_clock_forked();
    kernel_local_instance_forked(&worker.instance);
    kernel_process_forked(task, start->pid, getpid(), gettid());
    if (dup2((int)start->handles[2], STDERR_FILENO) < 0) fail("cannot take the client's standard error");
    ControlExec exec;
    if (kernel_control_exec_decode(start->record, start->size, &exec)) fail("the request is not one");
    for (int fd = 0; fd < 3; ++fd) guest_fd_close(&self->files, fd); // the first process's
    if (exec.tty) {
        close((int)start->handles[2]);
        if (posix_pty_bridge_start(task, &self->files, (int)start->handles[0], (int)start->handles[1], -1,
                                   exec.tty_cols, exec.tty_rows))
            fail("cannot allocate the exec pseudo-terminal");
    } else {
        for (int fd = 0; fd < 3; ++fd) {
            GuestFdResource stream;
            if (host_file_open((int)start->handles[fd], NULL, &kernel_block_hooks, &stream) ||
                guest_fd_install(&self->files, fd, stream, 0) < 0)
                fail("cannot install the standard streams");
        }
    }
    kernel_files_after_fork(&self->kernel_files, 1);
    LinuxPreparedProgram *prepared = &self->current_program;
    char what[KERNEL_PATH_MAX + 16];
    int error = kernel_process_enter_outside(task, &self->kernel_files, &exec, &prepared->program.exec, what,
                                             sizeof(what));
    if (!error) snprintf(what, sizeof(what), "cannot run %s", exec.argv[0]);
    GuestMachine target_machine = LINUX_GUEST_MACHINE;
    if (!error) target_machine = detect_and_configure_guest_arch(self, &prepared->program.exec);
    kernel_current = task; // the credentials that prepare and install the program
    const char *why = NULL;
    if (!error) error = prepare_program(&self->kernel_files, target_machine, &prepared->program, &why);
    if (!error) {
        kernel_process_show(&self->process, &prepared->program.exec);
        kernel_task_name_after(task, &prepared->program.exec);
        darwin_arena(&self->space, &prepared->program);
        LinuxDarwinExecInfo dinfo;
        linux_capture_darwin_exec(&dinfo, &prepared->program);
        error = linux_program_install(&self->space, &worker.instance.instance, prepared, &worker.cpu_aux, program);
        if (!error) {
            program_installed(self, program);
            linux_activate_program(&self->process, task, program, &prepared->program.exec, &dinfo, 0);
        } else {
            linux_drop_darwin_exec(&dinfo);
        }
    }
    kernel_current = NULL;
    if (error) {
        fprintf(stderr, "vmia: %s: %s\n", what, why ? why : strerror(-error));
        _exit(EXIT_WORKER_FAILURE);
    }
    kernel_control_exec_free(&exec);
    free((void *)start->record);
}

// The worker's side of its signals (host/linux/signals.h).
static KernelTask *thread_task(LinuxGuestThread *thread) { return &worker_thread(thread)->task; }
static LinuxGuestThread *task_guest(KernelTask *task) { return &task_thread(task)->guest; }

static LinuxSignals *process_signals(const KernelProcess *process) { return &worker_process(process)->signals; }

static void receive_child_signals(LinuxSignals *signals) {
    WorkerProcess *self = (WorkerProcess *)((char *)signals - offsetof(WorkerProcess, signals));
    // An inline vfork parent may have lent its only thread to another child.
    // Its saved mask still applies to notifications received during the suspension.
    for (WorkerVfork *child = self->running_vforks; child; child = child->next_running) {
        KernelTask *task = child->child.process.tasks;
        if (!task) continue;
        for (KernelProcess *process = task->process; process; process = kernel_vfork_parent(process))
            kernel_signal_receive_children(processes(), process, task);
    }
    kernel_signal_receive_children(processes(), &self->process, NULL);
}

// The process runs the program `start` installed: the ABI its system calls and signal frames
// follow is a 32-bit program's, or the machine's own.
static void program_installed(WorkerProcess *self, const LinuxProgram *start) {
    const GuestAbi *abi = self->process.machine == LINUX_GUEST_MACHINE ? &LINUX_GUEST_ABI : cross_guest(start->machine)->abi;
    if (start->machine == GUEST_AARCH32) abi = &guest_abi_aarch32;
#if !defined(__aarch64__)
    else if (start->machine == GUEST_I386) abi = &guest_abi_ia32;
#endif
    kernel_process_program_installed(&self->process, abi, (GuestAddress){start->vdso});
}

// A guest process of this host process, empty: what main sets up, or a fork child (new_child). NULL
// without memory.
static WorkerProcess *make_process(void) {
    WorkerProcess *self = calloc(1, sizeof(*self));
    if (!self) return NULL;
    self->process.machine = LINUX_GUEST_MACHINE;
    self->process.abi = &LINUX_GUEST_ABI;
    self->process.host = linux_host_system(&host_mem, &host_task, &host_events);
    self->process.memory = &self->space.memory;
    self->process.files = &self->kernel_files;
    self->process.sockets = &self->sockets;
    kernel_locks_init(&self->process.locks);
    self->sockets = (GuestSockets){.memory = &self->space.memory, .files = &self->files,
                                   .kernel_files = &self->kernel_files, .unlock = kernel_block_begin_current,
                                   .lock = kernel_block_end_current};
    linux_signals_open(&self->signals, &self->process, &self->files);
    self->main_thread.task = (KernelTask){.process = &self->process};
    self->control_task = (KernelTask){.process = &self->process};
    self->control = -1;
    return self;
}

// The guest process this host process runs, empty: what main sets up.
static WorkerProcess *new_process(void) {
    WorkerProcess *self = make_process();
    if (!self) fail("cannot allocate the guest process");
    return self;
}

const DebugOptionInfo linux_worker_debug_options[] = {
#if defined(__aarch64__)
    {"aarch64-4k", NULL, "use 4 KiB guest pages for AArch64 Linux binaries"},
#endif
    {"darwin-virtual-frame", "PATH", "write latest virtual WindowServer IOSurface frame as PPM"},
    {"darwin-virtual-events", "SPEC", "script virtual WindowServer input events (e.g. click:X,Y;key:0x24)"},
    {"darwin-gpu", "auto|vulkan|soft", "select Darwin guest GPU backend (vulkan probes host Vulkan/Lavapipe, soft uses core software)"},
    {"darwin-air", "auto|c|llvm", "select AIR->SPIR-V translator backend (auto prefers host libLLVM, c forces pure-C Route A, llvm forces Route B)"},
    {"darwin-gpu-trace", "0|1|2|3|perf", "trace Vulkan render passes, pipelines, draw calls (3 enables shadow cache check, perf logs [vk-perf] only)"},
    {"darwin-jetsam-budget", "N", "dynamic live process budget for Android managed jetsam (0=unlimited, default 32 on Android)"},
    {"darwin-service-trace", NULL, "trace Darwin Mach/XPC service lookups and RPCs to stderr"},
    {"test-hooks", NULL, "for tests: the guest may ask for a descriptor's host handle"},
    {"syscall-stats", "SECONDS",
     "each guest thread counts its system calls and their time, and says which every SECONDS (0: as it ends; as strace -c)"},
    {"attach-kick", NULL, "for tests: kick each guest thread once it is attached to the engine, before it has its registers"},
    {"wasm-snap-out", "PATH", "write a VMIAWASM v3 snapshot of a native wasm32 guest to PATH"},
    {"wasm-snap-after", "N", "capture native wasm32 snapshot after N stdout writes"},
    {"wasm-interp", NULL, "force interpreter for native wasm32 guests (disable JIT)"},
    {NULL, NULL, NULL},
};

const DebugOptionInfo *const instance_debug_options[] = {
#if defined(__aarch64__)
    aarch64_shadow_debug_options, gdb_rsp_debug_options, linux_shadow_debug_options, linux_cross_debug_options,
    linux_syscall_filter_debug_options,
    host_file_debug_options, linux_cloudfs_debug_options, snapshot_session_debug_options, linux_worker_debug_options, window_debug_options,
    linux_gui_debug_options, NULL,
#else
    x86_shadow_debug_options, gdb_rsp_debug_options, linux_shadow_debug_options, linux_interp_debug_options, linux_cross_debug_options,
    linux_syscall_filter_debug_options,
    host_file_debug_options, linux_cloudfs_debug_options, snapshot_session_debug_options, linux_worker_debug_options, window_debug_options,
    linux_gui_debug_options, NULL,
#endif
};

static const char *const sandboxes[] = {"none", NULL};
const RunHost instance_host = {
    .platform = LINUX_GUEST_PLATFORM, .sandboxes = sandboxes, .empty_root = true, .pack_root = true, .cache_policy = true,
    .cloudfs = true,
    .publish = true, .names = true, .detach = true,
    .exec = true, .serial = true, .snapshot = true, .gui = true, .gpu = true, .audio = true, .gui_screen = true,
    .boot_darwin = true,
#if !defined(__aarch64__)
    .isa_aarch64 = true,
#endif
};

// The worker is a fork of this process (host/linux/zygote.h), never this executable started anew.
int instance_role(int argc, char **argv) {
    (void)argc;
    (void)argv;
    return -1;
}

int instance_list_devices(void) {
    fputs("vmia: this host has no devices to choose from\n", stderr);
    return INSTANCE_FAILED;
}

int instance_control_request(const char *socket_path, const char *command, const char *file,
                             char *message, size_t capacity) {
    (void)socket_path;
    (void)command;
    (void)file;
    if (message && capacity) snprintf(message, capacity, "direct control-socket requests are not available on this host yet");
    return CONTROL_REJECTED;
}

int instance_control_exec(const char *socket_path, const RunSpec *spec) {
    (void)socket_path;
    (void)spec;
    fputs("vmia: direct control-socket exec is not available on this host yet\n", stderr);
    return INSTANCE_FAILED;
}

int instance_inspect(const RunStrings *args) {
    (void)args;
    fputs("vmia: inspect is not available on this host yet\n", stderr);
    return INSTANCE_FAILED;
}

int instance_trace_darwin(const RunStrings *args) {
    (void)args;
    fputs("vmia: trace-darwin is not available on this host yet\n", stderr);
    return INSTANCE_FAILED;
}

// Where the translations of this user's programs are kept between instances
// (refactor/30-persistent-translations.md), into `out`; NULL for none.
static const char *translation_cache(const RunSpec *spec, char *out, size_t size) {
    if (!spec->state_dir || debug_option("no-translation-cache")) return NULL;
    return snprintf(out, size, "%s/cache/translations", spec->state_dir) < (int)size ? out : NULL;
}

static const DirFsBrokerOps linux_dir_fs_broker = {
    .openat = linux_broker_openat,
    .fstatat = linux_broker_fstatat,
    .readlinkat = linux_broker_readlinkat,
    .mkdirat = linux_broker_mkdirat,
    .mknodat = linux_broker_mknodat,
    .unlinkat = linux_broker_unlinkat,
    .utimensat = linux_broker_utimensat,
    .symlinkat = linux_broker_symlinkat,
    .renameat2 = linux_broker_renameat2,
    .linkat = linux_broker_linkat,
    .fdpath = linux_broker_fdpath,
    .fchmod = linux_broker_fchmod,
    .forget_dir = linux_broker_forget_dir,
    .link_file = linux_broker_link_file,
    .open_no_links = linux_broker_open_no_links,
    .stat_whole = linux_broker_stat_whole,
};

static void enter_worker_cage(const RunSpec *spec, int restore) {
    if (spec->unsafe || worker.multi || restore || spec->gpu || spec->gui || spec->audio ||
        debug_option("no-seccomp"))
        return;
    // Both Linux 5.13+ (Landlock) and pre-5.13 Linux (Brokered I/O) route socket(), fchmod(),
    // futimens() (the broker refuses these two on a read-only mount) and a descriptor's locks
    // (its /proc fdinfo, which no Landlock rule opens) through the broker and enforce the same pure-additive worker allowlist + graylist with
    // default SECCOMP_RET_KILL_PROCESS (host/linux/syscall_policy.h).
    host_file_set_caged(1);
    // Owner records (core/fd/owner.h): the cage has no attribute calls, so the broker keeps them.
    host_file_set_owner_broker(linux_broker_owner);
    // A guest's own extended attributes: the cage has no attribute calls (BIO_XATTR).
    host_file_set_xattr_broker(linux_broker_xattr);
    // Internal VMIA directory/storage attributes (user.vmia.dirflags, user.vmia.rootless) for Darwin datavaults.
    host_file_set_internal_xattr_broker(linux_broker_internal_xattr);
    host_file_set_futimens_broker(linux_broker_futimens);
    host_file_set_fd_locks_broker(linux_broker_fd_locks);
    host_file_set_fchmod_broker(linux_broker_fchmod);
    // With AT_SYMLINK_NOFOLLOW musl uses fchmodat2, even on a Landlock host.
    host_file_set_fchmodat_broker(linux_broker_fchmodat);
    posix_host_net_set_socket_broker(linux_broker_socket);
    if (linux_sandbox_landlock_active()) {
        if (linux_syscall_filter_install_worker(1))
            fail("cannot install Landlock worker allowlist (--debug no-seccomp or --unsafe runs without it)");
        return;
    }
    dir_fs_set_broker(&linux_dir_fs_broker);
    host_file_set_reopen_broker(linux_broker_reopen);
    linux_broker_set_caged(1);
    if (linux_syscall_filter_install_worker(0))
        fail("cannot install worker seccomp cage (--debug no-seccomp or --unsafe runs without it)");
}

// Whether the instance may run Darwin programs that draw through the host's Vulkan, asked before the
// program is known: --debug darwin-gpu, or a display and a root with macOS's libraries (a root that is
// no directory may have them).
static int darwin_gpu_wanted(const RunSpec *spec) {
    if (debug_option("darwin-gpu") || spec->boot_darwin) return 1;
    if (!spec->gui) return 0;
    if (spec->root_kind == RUN_ROOT_PACK || !spec->root.host || !*spec->root.host) return 1;
    char library[PATH_MAX];
    return snprintf(library, sizeof(library), "%s/System/Library", spec->root.host) < (int)sizeof(library) &&
           access(library, F_OK) == 0;
}

// Where the host's Vulkan keeps the shaders it compiled for Darwin programs, made. 0, or -1 when none
// are kept.
static int vulkan_cache(const RunSpec *spec, char *path, size_t capacity) {
    if (!spec->state_dir || !*spec->state_dir || debug_option("no-translation-cache") ||
        snprintf(path, capacity, "%s/cache/vk", spec->state_dir) >= (int)capacity)
        return -1;
    linux_mkdir_p(path, 0700);
    return 0;
}

// Darwin's GPU before the sandbox hides the host's drivers.
static void start_darwin_gpu(const RunSpec *spec) {
    char cache[PATH_MAX], mesa[PATH_MAX];
    if (!vulkan_cache(spec, cache, sizeof(cache))) {
        kernel_gpu_vulkan_set_cache_dir(cache);
        if (snprintf(mesa, sizeof(mesa), "%s/mesa", cache) < (int)sizeof(mesa)) {
            linux_mkdir_p(mesa, 0700);
            setenv("MESA_SHADER_CACHE_DIR", mesa, 0); // Mesa's own setting: the library runs in this process
            setenv("MESA_SHADER_CACHE_DISABLE", "false", 0);
        }
    }
    // Defaults of the software renderer for a host without a GPU driver, which reads them when the
    // library is loaded into this process; a value the caller's environment has stays. A desktop's
    // many short shaders cost more to optimize than they run, and its level of detail is asked for
    // a pixel group, not a pixel; its threads take turns with the guest's.
    setenv("GALLIVM_PERF", "nopt,no_quad_lod", 0);
    if (sysconf(_SC_NPROCESSORS_ONLN) > 8) setenv("LP_NUM_THREADS", "8", 0);
    (void)linux_darwin_host();
}

static void enter_linux_sandbox(const RunSpec *spec) {
    if (spec->unsafe) return;
    const char *read_paths[64];
    const char *write_paths[64];
    size_t rcount = 0, wcount = 0;
    if (spec->root.host && *spec->root.host) {
        if (spec->root.read_only || spec->root.immutable || spec->upper || spec->root_kind == RUN_ROOT_PACK) {
            if (rcount < 64) read_paths[rcount++] = spec->root.host;
        } else {
            if (wcount < 64) write_paths[wcount++] = spec->root.host;
        }
    }
    if (spec->upper && *spec->upper && wcount < 64) write_paths[wcount++] = spec->upper;
    // Never grant the worker access to spec->state_dir ($VMIA_HOME) itself: prevents cross-instance
    // control socket hijacking ($VMIA_HOME/run/) and translation cache poisoning.
    for (size_t i = 0; i < spec->mount_count; ++i) {
        const char *h = mount_directory(i);
        if (!h || !*h) continue;
        if (spec->mounts[i].read_only || spec->mounts[i].immutable) {
            if (rcount < 64) read_paths[rcount++] = h;
        } else {
            if (wcount < 64) write_paths[wcount++] = h;
        }
    }
    char vk_cache[PATH_MAX];
    if (darwin_gpu_wanted(spec)) {
        // Vulkan's loader, and a driver as it compiles, read these when the guest opens its GPU.
        static const char *const drivers[] = {
            "/usr/share/vulkan", "/etc/vulkan", "/usr/share/glvnd", "/usr/lib64", "/usr/lib", "/lib64", "/lib",
        };
        for (size_t i = 0; i < sizeof(drivers) / sizeof(drivers[0]); ++i)
            if (rcount < 64 && access(drivers[i], R_OK) == 0) read_paths[rcount++] = drivers[i];
        // The one directory of the state directory the worker may write: compiled shaders, which it
        // alone makes and reads. No translation, socket or image is in it.
        if (!vulkan_cache(spec, vk_cache, sizeof(vk_cache)) && wcount < 64) write_paths[wcount++] = vk_cache;
    }
    const HostSandboxPolicy policy = {
        .read_paths = read_paths,
        .read_count = rcount,
        .write_paths = write_paths,
        .write_count = wcount,
        .allow_network = !spec->egress || strcmp(spec->egress, "deny") != 0,
        .allow_hypervisor = false,
    };
    if (host_sandbox_enter(&policy)) fail("cannot enter the host sandbox");
}

static void open_handoff(const RunSpec *spec) {
    const char *why = posix_handoff_open(spec->root.host, spec->restore, spec->root.read_only, spec->standby,
                                         &worker.pack, &worker.restore_fd, worker.pack_hash);
    if (why) fail_setting("--handoff", why);
}

int instance_run(const RunSpec *spec) {
    linux_instance_control_init(&worker.control);
    // Before any thread: what the host C library may open of its own once caged (syscall_filter.h).
    linux_syscall_filter_prepare_libc();
    if (spec->engine && strcmp(spec->engine, "hv") == 0)
        fail("--engine hv is only supported on macOS Apple Silicon");
#if !defined(__aarch64__)
    // Hybrid execution and a guest window exclude each other (refactor/44-hybrid-native.md): the
    // hybrid signal shells take GS for the thread block (gs:0x28, its engine state), where a
    // window's translated code has the window's base or its chunks' delta table in GS, so a host
    // signal in translated code (a guest's int3, a kick) would read and write guest memory there.
    if (debug_option("window") && debug_option("shadow-hybrid"))
        fail_setting("--debug shadow-hybrid", "does not run with --debug window");
    if (!debug_option("shadow-hybrid") && !debug_option("no-seccomp") && !debug_option("window")) {
        // Auto-enable native/shadow hybrid acceleration on audited Linux x86-64 CPUs in BOTH
        // default safe mode (protected by Landlock / zero-open seccomp-bpf cage + zero-trust
        // broker) and --unsafe mode. Unaudited CPUs fall back to pure shadow automatically.
        const char **merged = malloc((spec->debug.count + 1) * sizeof(*merged));
        if (merged) {
            if (spec->debug.count) memcpy(merged, spec->debug.items, spec->debug.count * sizeof(*merged));
            merged[spec->debug.count] = "shadow-hybrid";
            (void)debug_options_set(merged, spec->debug.count + 1, instance_debug_options);
        }
    }
#endif
    // -d: the instance is the child's; this process waits until it runs (host/posix/detach.h).
    int detached;
    if (spec->detach) {
        int ran = posix_detach(spec, &detached);
        if (ran) return ran < 0 ? INSTANCE_FAILED : detached;
    }
    int restore = spec->restore != NULL;
    worker.spec = spec;
    int waiting_for_cut = spec->handoff && spec->standby && !strcmp(spec->standby, "-");
    if (spec->handoff && !waiting_for_cut) open_handoff(spec);
    linux_trace_set_mask(linux_trace_parse(run_spec_trace(spec)));
    const char *stats = debug_option("syscall-stats");
    if (stats) { // 0: only as each thread ends
        double seconds = strtod(stats, NULL);
        linux_syscall_stats_set(seconds > 0 && seconds < 9e9 ? (int64_t)(seconds * 1e9) : INT64_MAX);
    }
    // Who the guest's first process is (--user), and whether execve honors set-ID bits; a restore
    // takes both from its snapshot instead (kernel_cred_adopt).
    if (kernel_identity_setup(spec->user, spec->allow_setuid ? "1" : NULL)) fail_setting("--user", "is not UID or UID:GID");
    // The window lies below every host mapping. It does not under Linux's legacy layout (an
    // unlimited stack rlimit), which maps libraries bottom-up from a third of the address space.
    const char *window_error = window_setting_from_debug(&worker.window);
    if (window_error) fail(window_error);
    int auto_window = 0;
    if (worker.window.kind == WINDOW_SETTING_NONE && lowest_mapping() < MM_ARENA_END) {
#if defined(__aarch64__)
        // An address space of 39 bits, which ends below the arena (some AArch64 kernels'): the
        // guest's addresses are then not the host's, but those of a window. Prefer a 64 GiB linear
        // window (single-instruction [x27, xN] addressing) and fall back to chunked if unavailable.
        worker.window = (WindowSetting){.kind = WINDOW_SETTING_LINEAR, .bytes = UINT64_C(64) << 30, .fork_host = 1};
        auto_window = 1;
#else
        fail("the worker must be a position-independent executable loaded above the guest arena");
#endif
    }
#if defined(__aarch64__)
    worker.arm_abi = guest_abi_aarch64;
    if (debug_option("aarch64-4k")) worker.arm_abi.page_size = 4096;
#endif
    const char *page_error = guest_abi_check_host_page(&LINUX_GUEST_ABI, (size_t)sysconf(_SC_PAGESIZE));
    if (page_error) fail(page_error);
    WorkerProcess *self = new_process();
    // The guest's address space. With --debug window, an experiment (refactor/22-single-process.md):
    // every guest process's memory in a guest window of its own (arch/window.h), as a host process
    // that holds several guest processes keeps each; --debug window-fork=host keeps the host's fork
    // for comparison, else a fork makes a guest process in this host process.
    worker.multi = worker.window.kind != WINDOW_SETTING_NONE && !restore && !worker.window.fork_host;
    if (worker.window.kind != WINDOW_SETTING_NONE) {
        if (open_window(self)) {
            if (auto_window && worker.window.kind == WINDOW_SETTING_LINEAR) {
                worker.window = (WindowSetting){.kind = WINDOW_SETTING_CHUNKED, .shift = WINDOW_SETTING_DEFAULT_SHIFT,
                                                .bytes = UINT64_C(16) << 30, .fork_host = 1};
                if (open_window(self)) fail("cannot reserve the guest window");
            } else {
                fail("cannot reserve the guest window");
            }
        }
    } else {
        linux_memory_init(&self->space, LINUX_GUEST_ABI.page_size, GUEST_BASE, LINUX_GUEST_ABI.task_size,
                          MM_ARENA_END, &self->process.locks.mm);
        if (LINUX_GUEST_ABI.arena_end && LINUX_GUEST_ABI.arena_end != MM_ARENA_END) {
            self->space.arena_low = LINUX_GUEST_ABI.arena_start;
            self->space.arena_end = LINUX_GUEST_ABI.arena_end;
        }
    }
    take_name();
    if (!spec->handoff && restore && !snapshot_is_http(spec->restore) && !snapshot_is_tcp(spec->restore)) {
        worker.restore_fd = open(spec->restore, O_RDONLY | O_CLOEXEC); // restore_snapshot says when it failed
        worker.restore_errno = worker.restore_fd < 0 ? errno : 0;
    }
    open_cloudfs(spec);
    open_instance(self);
    // Initialise the empty process table and broker before the standby
    // announces PINNED. No snapshot is opened or guest started here.
    if (waiting_for_cut) open_handoff(spec);
    linux_cross_engine_capture_build();
    // The file --debug gui-dump-png names, opened before the sandbox, which grants no such path.
    FILE *gui_dump = spec->gui && debug_option("gui-dump-png") ? fopen(debug_option("gui-dump-png"), "wb") : NULL;
    if (spec->gui && debug_option("gui-dump-png") && !gui_dump) fail("cannot open the file of --debug gui-dump-png");
    RunGui gui = {0};
    if (spec->gui) {
        char why[160] = "cannot initialize display";
        if (run_gui_parse(spec->gui, &gui, why, sizeof(why))) fail(why);
        if (gui.screen_width && gui.screen_height && kernel_darwin_shared(&worker.instance.instance)) {
            uint64_t scale = (gui.screen_width >= 1000 && gui.screen_height > gui.screen_width) ? 3u : 2u;
            atomic_store(&kernel_darwin_shared(&worker.instance.instance)->display_mode,
                         (uint64_t)gui.screen_width | ((uint64_t)gui.screen_height << 16) | (scale << 32));
        }
        linux_gui_prepare(&gui); // what the display loads from the host's files, before the sandbox
    }
    if (darwin_gpu_wanted(spec)) start_darwin_gpu(spec);
    enter_linux_sandbox(spec);
    // A restored process has the pid and tids its snapshot recorded (restore_snapshot).
    if (!restore && kernel_process_start(&self->main_thread.task, getpid(), gettid(), NULL))
        fail("cannot enter the process table");
    if (worker.multi) {
        kernel_inprocess_init(&worker.inprocess_storage, &self->process, &inprocess_ops, NULL, getpid());
        worker.inprocess = &worker.inprocess_storage;
    }
    worker.signals = (LinuxSignalsHost){.processes = &worker.instance.processes,
                                        .host_terminal = &worker.host_terminal,
                                        .engine = &worker.engine,
                                        .task = thread_task,
                                        .thread = task_guest,
                                        .signals = process_signals,
                                        .own = &self->signals,
                                        .receive_child_signals = receive_child_signals,
                                        .set = worker.multi ? &worker.inprocess_storage.set : NULL,
                                        .end_alone = end_alone_signal};
    linux_signals_init(&worker.signals);
    linux_signals_inherit(&self->process);
    // The instance's first process publishes its ports, before any fork.
    publish_ports(&spec->publish);
    worker.test_hooks = debug_option("test-hooks") != NULL;
    worker.attach_kick = debug_option("attach-kick") != NULL;

    // Setting up the process takes no lock: no other thread runs yet, and without a current task
    // (kernel_current) the block hooks have nothing to let go of.
    guest_fd_table_init(&self->files);
    uint64_t nofile[2];
    kernel_ptable_nofile(processes(), nofile);
    guest_fd_set_limit(&self->files, (int)nofile[0]);
    host_events_init(&self->files, &kernel_block_hooks);
    configure_egress();
    mount_file_systems(self);
    if (spec->gpu) {
        char why[160] = "cannot initialize GPU";
        LinuxGles *gles = linux_gles_start(why, sizeof(why));
        if (!gles) fail(why);
        worker.instance.instance.gpu = kernel_gpu_new(linux_gles_gpu(gles));
        if (!worker.instance.instance.gpu) fail("cannot initialize virtio-gpu");
    }
    if (spec->audio) {
        char why[160] = "cannot initialize audio";
        LinuxAudio *audio = linux_audio_start(why, sizeof(why));
        if (!audio) fail(why);
        worker.instance.instance.audio = kernel_audio_new(linux_audio_host(audio));
        if (!worker.instance.instance.audio) fail("cannot initialize /dev/dsp");
    }
    int darwin_gui_compositor_staged = linux_stage_darwin_gui_plugins(spec);
    if (spec->gui) {
        char why[160] = "cannot initialize display";
        worker.gui = linux_gui_start(&gui, &worker.instance.instance, &self->kernel_files,
                                     debug_option("wayland") != NULL, gui_dump, why, sizeof(why));
        if (!worker.gui) fail(why);
    }

    LinuxEngineConfig config = {
        .handler = handle_syscall,
        .safe_point = safe_point,
        .sent_signal = linux_signals_catch,
        .model = &worker.cpu,
        .failed = thread_failed,
        .code_share = &worker.instance.shared->code_share,
        .code_share_area = &worker.instance.shared->code_share_area,
        .processes = &worker.instance.processes,
        .instance = &worker.instance.instance,
    };
    configure_engine(&self->process, &config, restore);
#if defined(__aarch64__)
    GuestVdsoCounter counter = {0};
#else
    GuestVdsoCounter counter = x86_shadow_vdso_counter(&config.insn_policy, NULL, host_keeps_time_on_tsc());
#endif
    guest_vdso_clock_setup(&counter);
    // Here a worker is clean, but for the first process's standard streams (and the terminal they
    // give it), which the zygote's workers close: the zygote is forked, and a worker it starts goes
    // on from here.
    if (!restore) install_standard_streams(self);
    // The banks the instance's processes share translations in, before anything forks. When a guest
    // lives in a host-side window (windowed mode, e.g. Android ARM64), the shared banks sit outside
    // the guest window and never collide with restored guest mappings, so snapshot restores can
    // share and persist translations across all restored and post-restore processes too.
    char cache[KERNEL_PATH_MAX];
    const LinuxShadowShare share = {.cache_directory = translation_cache(spec, cache, sizeof(cache)),
                                    .root = spec->root.host};
    if ((!restore || worker.window.kind != WINDOW_SETTING_NONE) && chosen_engine() == &linux_shadow_engine)
        linux_shadow_share_reserve(restore ? spec->restore : spec->argv.items[0], &share,
                                   &worker.instance.shared->code_share_area);
    if (!restore) linux_cross_engine_name(spec, share.cache_directory);
#if !defined(__aarch64__)
    isa_start(spec);
#endif
    // Lock the worker (and its zygote + all future guest children) into the minimal seccomp-bpf
    // cage with zero direct path/socket syscalls, routing all mount-relative I/O via the broker.
    enter_worker_cage(spec, restore);
    // Several guest processes in this host process need no clean workers: a vfork child's execve
    // starts its program here (exec_inprocess).
    const LinuxZygoteStart *started =
        worker.multi ? NULL : linux_zygote_start(processes(), &worker.process_host, zygote_fork, self);
    if (started) restore = 0;
    if (restore) {
        ShadowFileIdentity snapshot;
        const int shares = restore_snapshot(self, spec->restore, &config, &snapshot) &&
                           chosen_engine() == &linux_shadow_engine;
        // The shared banks, now that the restored memory has the addresses it needs. What an instance
        // keeps of its translations is for the next one of the same snapshot. The zygote was forked
        // before: programs its workers start translate for themselves, forks of this process share.
        if (shares) {
            char name[128];
            snprintf(name, sizeof(name), "snapshot %llx:%llx %llx %llx.%llx", (unsigned long long)snapshot.dev,
                     (unsigned long long)snapshot.ino, (unsigned long long)snapshot.size,
                     (unsigned long long)snapshot.ctime_sec, (unsigned long long)snapshot.ctime_nsec);
            const LinuxShadowShare kept = {.cache_directory = share.cache_directory};
            linux_shadow_share_reserve(name, &kept, &worker.instance.shared->code_share_area);
        }
        // Snapshot file is now closed: lock restored worker into the same seccomp-bpf cage.
        enter_worker_cage(spec, 0);
        GuestFileDescription *restored_pty = NULL;
        GuestFileDescription *restored_pty_notify = NULL;
        if (!kernel_pty_attach_console(&worker.instance.instance, &self->files, &restored_pty) && restored_pty) {
            int in_dup = fcntl(STDIN_FILENO, F_DUPFD_CLOEXEC, 3);
            int out_dup = fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 3);
            if (in_dup >= 0 && out_dup >= 0) {
                restored_pty_notify = guest_file_retain(restored_pty);
                if (posix_pty_bridge_attach(restored_pty, in_dup, out_dup, -1)) {
                    close(in_dup);
                    close(out_dup);
                    guest_file_release(restored_pty_notify);
                    restored_pty_notify = NULL;
                }
            } else {
                if (in_dup >= 0) close(in_dup);
                if (out_dup >= 0) close(out_dup);
                guest_file_release(restored_pty);
            }
        }
        keep_shared_memory(self);
#if defined(__aarch64__)
        guest_isa = config.isa;
#else
        guest_isa = config.insn_policy.isa;
#endif
        DarwinAbiState *dstate = kernel_darwin_state(&self->process);
        if (dstate) {
            if (self->process.abi && self->process.abi != &dstate->abi) {
                dstate->linux_abi = self->process.abi;
                dstate->abi = *self->process.abi;
                dstate->abi.signal_frame_push = kernel_darwin_signal_frame;
                self->process.abi = &dstate->abi;
            }
            dstate->active = 1;
            worker.mounts.vfs.dev.write_console = write_console;
            linux_cross_engine_name_darwin();
            kernel_wake_ring_self(&worker.instance.wake);
        }
        worker.engine = start_engine(self, self->process.abi->machine, &config);
        if (worker.engine && worker.engine->mapped_file) {
            for (size_t i = 0; i < self->restored_code_files.count; ++i) {
                worker.engine->mapped_file(self->engine, self->restored_code_files.items[i].start,
                                           self->restored_code_files.items[i].size,
                                           self->restored_code_files.items[i].offset,
                                           &self->restored_code_files.items[i].file);
            }
        }
        free(self->restored_code_files.items);
        self->restored_code_files.items = NULL;
        self->restored_code_files.count = self->restored_code_files.cap = 0;
        if (shares) share_restored_code(self, &snapshot);
        start_restored_threads(self);
        if (restored_pty_notify) {
            // Now that start_restored_threads has registered host PID/TID and armed signal delivery,
            // update the console size and send SIGWINCH so a restored shell redraws its prompt.
            unsigned cols = spec->tty_cols > 0 ? (unsigned)spec->tty_cols : 0;
            unsigned rows = spec->tty_rows > 0 ? (unsigned)spec->tty_rows : 0;
            if (!cols || !rows) {
                struct winsize ws = {.ws_col = 80, .ws_row = 24};
                if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) && ioctl(STDIN_FILENO, TIOCGWINSZ, &ws)) {
                    ws.ws_col = 80;
                    ws.ws_row = 24;
                }
                if (!cols) cols = ws.ws_col ? ws.ws_col : 80;
                if (!rows) rows = ws.ws_row ? ws.ws_row : 24;
            }
            (void)kernel_pty_console_attached(guest_file_resource(restored_pty_notify), cols, rows);
            guest_file_release(restored_pty_notify);
        }
        start_control(self);
        posix_detach_ready();
        run_thread(&self->main_thread, NULL, NULL);
        pthread_exit(NULL);
    }
#if defined(__aarch64__)
    guest_isa = config.isa;
#else
    guest_isa = config.insn_policy.isa;
#endif
    LinuxProgram program;
    if (started) {
        if (started->spawn) start_spawn(self, started, &program);
        else start_record(self, started, &program);
    } else {
        if (spec->tty) {
            unsigned cols = spec->tty_cols > 0 ? (unsigned)spec->tty_cols : 0;
            unsigned rows = spec->tty_rows > 0 ? (unsigned)spec->tty_rows : 0;
            if (!cols || !rows) {
                struct winsize ws = {.ws_col = 80, .ws_row = 24};
                if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) && ioctl(STDIN_FILENO, TIOCGWINSZ, &ws)) {
                    ws.ws_col = 80;
                    ws.ws_row = 24;
                }
                if (!cols) cols = ws.ws_col ? ws.ws_col : 80;
                if (!rows) rows = ws.ws_row ? ws.ws_row : 24;
            }
            int in_dup = fcntl(STDIN_FILENO, F_DUPFD_CLOEXEC, 3);
            int out_dup = fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 3);
            for (int fd = 0; fd < 3; ++fd) guest_fd_close(&self->files, fd);
            if (in_dup < 0 || out_dup < 0 ||
                posix_pty_bridge_start(&self->main_thread.task, &self->files, in_dup, out_dup, -1, cols, rows))
                fail("cannot allocate the pseudo-terminal");
        }
        const char *path = spec->argv.items[0];
        LinuxPreparedProgram *prepared = &self->current_program;
        RunStrings environment;
        if (run_spec_environment(spec, environ, &environment)) fail("cannot allocate the guest's environment");
        if (darwin_gui_compositor_staged && !spec->boot_darwin) {
            int has_insert = 0;
            for (size_t i = 0; i < environment.count; ++i) {
                if (environment.items[i] && strncmp(environment.items[i], "DYLD_INSERT_LIBRARIES=", 22) == 0) {
                    has_insert = 1;
                    break;
                }
            }
            if (!has_insert) (void)run_strings_add(&environment, "DYLD_INSERT_LIBRARIES=/run/vmia/VMIACompositor.dylib");
        }
        // The guest starts in the directory the caller is in when the root is the host's own.
        if (spec->cwd && kernel_files_chdir(&self->kernel_files, spec->cwd)) fail_setting("-w", "is not a directory of the guest");
        int error = kernel_exec_search(&self->kernel_files, path, spec->argv.count, (char *const *)spec->argv.items,
                                     environment.count, (char *const *)environment.items, &prepared->program.exec);
        free(environment.items);
        if (!error && wasm32_is_magic(prepared->program.exec.contents.data, prepared->program.exec.contents.size)) {
            kernel_process_show(&self->process, &prepared->program.exec);
            kernel_task_name_after(&self->main_thread.task, &prepared->program.exec);
            if (!started) start_control(self);
            const char *snap_out = debug_option("wasm-snap-out");
            const char *snap_after_s = debug_option("wasm-snap-after");
            uint64_t snap_after = snap_after_s ? (uint64_t)strtoull(snap_after_s, NULL, 10) : 0;
            int enable_asyncify = (spec->name && spec->name[0]) || (snap_out != NULL);
            char werr[256] = {0};
            int rc = wasm32_guest_run(&self->main_thread.task, prepared->program.exec.contents.data,
                                      prepared->program.exec.contents.size,
                                      prepared->program.exec.program[0] ? prepared->program.exec.program : path,
                                      prepared->program.exec.argc, prepared->program.exec.argv,
                                      prepared->program.exec.envc, prepared->program.exec.envp,
                                      enable_asyncify, snap_out, snap_after, werr, sizeof(werr));
            if (rc == 125 && werr[0]) fprintf(stderr, "vmia: %s\n", werr);
            _exit(rc & 0xff);
        }
        GuestMachine target_machine = LINUX_GUEST_MACHINE;
        if (!error) target_machine = detect_and_configure_guest_arch(self, &prepared->program.exec);
        if (!error) error = prepare_program(&self->kernel_files, target_machine, &prepared->program, NULL);
        if (!error) darwin_arena(&self->space, &prepared->program);
        if (error) {
            fprintf(stderr, "vmia: cannot run %s: %s\n", path, strerror(-error));
            _exit(EXIT_WORKER_FAILURE);
        }
        kernel_process_show(&self->process, &prepared->program.exec);
        kernel_task_name_after(&self->main_thread.task, &prepared->program.exec);
        LinuxDarwinExecInfo dinfo;
        linux_capture_darwin_exec(&dinfo, &prepared->program);
        if ((error = linux_program_install(&self->space, &worker.instance.instance, prepared,
                                           &worker.cpu_aux, &program))) {
            linux_drop_darwin_exec(&dinfo);
            fprintf(stderr, "vmia: cannot load %s: %s\n", path, strerror(-error));
            _exit(EXIT_WORKER_FAILURE);
        }
        program_installed(self, &program);
        if (self->process.machine == GUEST_AARCH64 && processes() && processes()->records) {
            if (spec->boot_darwin) {
                processes()->records->flags |= KERNEL_PID_TABLE_DARWIN_BOOT | KERNEL_PID_TABLE_DARWIN_EXTERNAL_ROOT;
                if (spec->sandbox && !strcmp(spec->sandbox, "none"))
                    processes()->records->flags |= KERNEL_PID_TABLE_DARWIN_UNSANDBOXED;
                (void)kernel_ptable_darwin_start_init(processes(), self->process.pid);
            } else if (processes()->records->flags & KERNEL_PID_TABLE_DARWIN_BOOT) {
                (void)kernel_ptable_darwin_join_init(processes(), self->process.pid);
            }
        }
        linux_activate_program(&self->process, &self->main_thread.task, &program, &prepared->program.exec, &dinfo, 1);
        posix_detach_ready();
    }
    set_process_info(self);
    if (program.darwin_macho) linux_cross_engine_name_darwin();
    worker.engine = start_engine(self, program.machine, &config);
    isa_open(self, 0);
    self->main_thread.guest.tid = (uint32_t)gettid();
    self->live_threads = 1;
    kernel_task_link(&self->main_thread.task);
    receive_signals(&self->process);
    if (kernel_ptable_needs_child_receiver(processes(), self->process.pid) &&
        linux_signals_watch_children(&self->process))
        fail("cannot watch the worker's children");
    // The control channel is the first worker's alone, as a host fork's child has no control thread.
    if (!started) start_control(self);

    run_thread(&self->main_thread, &program, NULL);
    // The main thread ended and others go on: the process ends with the last of them.
    pthread_exit(NULL);
}

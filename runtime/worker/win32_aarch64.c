#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "../host/win32/worker.h"
#include "../core/instance/launch.h"
#include "../host/win32/broker.h"
#include "../host/win32/children.h"
#include "../host/win32/fd_events.h"
#include "../host/win32/host_file.h"
#include "../host/win32/host_pipe.h"
#include "../host/win32/image.h"
#include "../host/win32/instance.h"
#include "../host/win32/memory.h"
#include "../host/win32/mounts.h"
#include "../host/win32/signals.h"
#include "../host/win32/snapshot.h"
#include "../host/win32/threads.h"
#include "../host/win32/win_hal.h"
#include "../host/win32/usage.h"
#include "../host/win32/window_memory.h"
#include "../abi/guest_abi.h"
#include "core/task/cred.h"
#include "core/event/epoll.h"
#include "host/win32/errno_map.h"
#include "core/task/exec_hooks.h"
#include "core/event/futex.h"
#include "../core/guest.h"
#include "../core/net/unix_socket.h"
#include "core/task/sys_process.h"
#include "core/event/pipe.h"
#include "core/task/program.h"
#include "core/util/sha256.h"
#include "core/task/sys_process.h"
#include "core/task/sys_signal.h"
#include "core/task/sys_task.h"
#include "core/task/task.h"
#include "core/task/vdso.h"
#include "core/task/execve.h"
#include "../arch/aarch64/insn_isa.h"
#include "../engine/shadow/aarch64.h"
#include "../engine/shadow/gdb_rsp.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    WIN_GUARD_BYTES = 64 * 1024,
    WIN_LOW_WINDOW = UINT64_C(1) << 32,
    WIN_GUEST_STACK_SIZE = 8 << 20,
    WIN_DISPATCH_STACK_SIZE = 1 << 18,
};

typedef struct WinThread {
    AArch64ThreadState arch; // Must be first so AArch64ThreadState* == WinThread*.
    void *dispatch_stack;
    WindowsGuestThread guest;
    // Where the thread enters translated code next, until it does (engine/shadow/aarch64.h).
    uint64_t start_pc;
    // The Windows thread, which a kick suspends to steer it to a safe point (kick_thread). Set once
    // it exists; closed as the thread exits.
    HANDLE host;
} WinThread;

static WinThread *thread_of(KernelTask *task) {
    return (WinThread *)((char *)task - offsetof(WinThread, guest.task));
}

// The worker's one lock, `lock`, is held by every thread that runs anything but guest code: system
// calls, translation and the write-watch fault handler. A call that blocks in the host drops it
// (win_arm64_hooks). The process's locks are in KERNEL_LOCKS_HOST mode with this lock as theirs
// (KernelLocks.host), so that a snapshot's control thread holds it as core/ expects.
static struct {
    KernelProcess process; // its memory is image.memory
    AArch64ShadowSpace *shadow; // the engine of image.memory
    WindowsInstance instance; // the process's instance (host/win32/instance.h)
    WindowsImage image;
    WindowsWindow window; // the guest window image.memory is in, when there is one (window_memory.h)
    GuestFdTable files;
    KernelFiles kernel_files; // the mount table, working directory and umask over `files`
    WindowsMounts mounts;     // what the guest's file systems are made of
    KernelProgram program;    // the program that runs now: /proc/self shows it
    SRWLOCK lock;
    // What a thread that waits for another's translation sleeps on, with `lock`
    // (AArch64ShadowHost.wait).
    CONDITION_VARIABLE translated;
    KernelFutexTable futex;
    KernelFutexWords futex_words; // PI futexes and robust lists: core/'s, waiting in `futex`
    // Guest addresses below 4 GiB are at fixed_bias + address on the host when redirect_low_window
    // is set: a fixed-address program whose own addresses Windows has taken runs from the
    // reservation [reservation, reservation + reservation_size) (place_fixed).
    uintptr_t reservation;
    size_t reservation_size;
    uintptr_t fixed_bias;
    int redirect_low_window;
    int started; // guest code runs: fixed_bias and redirect_low_window no longer change
    uint64_t syscalls;
    // The CPU the guest is shown (abi/cpu_model.h) and the instruction set it is held to
    // (abi/isa_policy.h, arch/aarch64/insn_isa.h), chosen at start (--cpu).
    GuestCpuModel cpu;
    GuestIsaPolicy isa;
    char cpu_features[1024]; // /proc/cpuinfo's Features
} win_engine;

static void fatal_stop(uint64_t guest_pc, uint64_t fault_addr, int code, const char *reason) __attribute__((noreturn));
static void fatal_stop(uint64_t guest_pc, uint64_t fault_addr, int code, const char *reason) {
    fprintf(stderr, "vmia: stopped at %#llx (address %#llx): %s\n",
            (unsigned long long)guest_pc, (unsigned long long)fault_addr, reason);
    ExitProcess((UINT)code);
}

// ---- The engine's host (engine/shadow/aarch64.h) ----------------------------------------------

static void *allocate_code(size_t size) {
    return VirtualAlloc(NULL, size, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
}

static void release_code(void *address, size_t size) {
    (void)size;
    VirtualFree(address, 0, MEM_RELEASE);
}

static void write_code(void *destination, const void *source, size_t size) {
    memcpy(destination, source, size);
    FlushInstructionCache(GetCurrentProcess(), destination, size);
}

static void patch_code(uint32_t *site, uint32_t instruction) {
    __atomic_store_n(site, instruction, __ATOMIC_RELEASE);
    FlushInstructionCache(GetCurrentProcess(), site, sizeof(uint32_t));
}

static int protect(uint64_t guest_address, size_t size, int writable) {
    DWORD old_prot;
    return VirtualProtect(guest_memory_data(&win_engine.image.memory, guest_address), size,
                          writable ? PAGE_READWRITE : PAGE_READONLY, &old_prot) ? 0 : -1;
}

static void lock_engine(void) { AcquireSRWLockExclusive(&win_engine.lock); }
static void unlock_engine(void) { ReleaseSRWLockExclusive(&win_engine.lock); }
static int trylock_engine(void) { return TryAcquireSRWLockExclusive(&win_engine.lock) != 0; }
static void wait_engine(void) { SleepConditionVariableSRW(&win_engine.translated, &win_engine.lock, INFINITE, 0); }
static void wake_engine(void) { WakeAllConditionVariable(&win_engine.translated); }

static KernelTask *task_of_state(AArch64ThreadState *state) { return &((WinThread *)state)->guest.task; }

static void fatal_signal(uint64_t guest_pc, uint64_t address, int signal, const char *reason) __attribute__((noreturn));
static void fatal_signal(uint64_t guest_pc, uint64_t address, int signal, const char *reason) {
    gdb_rsp_on_exit(NULL, signal); // a debugger's session hears of it (engine/shadow/gdb_rsp.h)
    fatal_stop(guest_pc, address, 128 + signal, reason);
}

static void raise_window_fault(AArch64ThreadState *state, int signal, int code, uint64_t guest_address);
static void end_at_safe_point(AArch64ThreadState *state) __attribute__((noreturn));

// Code translated from shared mappings is not watched yet (no protect_shared): pending a run of
// the aarch64 cases on Windows ARM64 hardware (runtime/refactor/19-layout.md 2.1). A guest window's
// (window_memory.h) are set as the engine starts (open_process).
static AArch64ShadowHost shadow_host = {
    .memory = &win_engine.image.memory,
    .fixed_bias = &win_engine.fixed_bias,
    .redirect_low_window = &win_engine.redirect_low_window,
    .cpu = &win_engine.cpu,
    .isa = &win_engine.isa,
    .watch = 1,
    .restore_on_invalidate = 1,
    .allocate_code = allocate_code,
    .release_code = release_code,
    .write_code = write_code,
    .patch_code = patch_code,
    .protect = protect,
    .lock = lock_engine,
    .unlock = unlock_engine,
    .trylock = trylock_engine,
    .wait = wait_engine,
    .wake = wake_engine,
    .task = task_of_state,
    .fatal = fatal_signal,
    .ended = end_at_safe_point,
};

// ---- Kicks: a thread in translated code to its safe point --------------------------------------
//
// windows_threads_set_kick: SuspendThread, GetThreadContext, and where the thread is at the start
// of a guest instruction's translation (aarch64_shadow_guest_pc_exact), SetThreadContext to the
// async signal trampoline with that guest pc (engine/shadow/aarch64.h). The same steering as
// macOS's interrupt_guest in a host signal handler (host/darwin/fixed_native.c). A thread that is not in
// translated code reaches the kernel by itself, or goes back into translated code, where the next
// kick (kernel_signal_stop_others kicks every 10 ms) finds it; one in translated code between two
// instruction starts is tried again until it reaches one.

// Mirror: worker/win32_x86_64.c:kick_thread
static void kick_thread(WindowsGuestThread *guest) {
    enum { KICK_ATTEMPTS = 200 };
    WinThread *thread = (WinThread *)((char *)guest - offsetof(WinThread, guest));
    HANDLE host = __atomic_load_n(&thread->host, __ATOMIC_ACQUIRE);
    // The thread itself (a signal it posts to itself) takes its signals as its system call ends.
    if (!host || GetThreadId(host) == GetCurrentThreadId()) return;
    for (int attempt = 0; attempt < KICK_ATTEMPTS; ++attempt) {
        if (SuspendThread(host) == (DWORD)-1) return;
        CONTEXT context = {.ContextFlags = CONTEXT_CONTROL};
        int in_bank = 0, steered = 0;
        uint64_t guest_pc;
        if (GetThreadContext(host, &context) && aarch64_shadow_find_exact(win_engine.shadow, (uintptr_t)context.Pc, &guest_pc, &in_bank)) {
            thread->arch.trap_arg = guest_pc;
            context.Pc = (DWORD64)(uintptr_t)aarch64_shadow_async_signal_trampoline;
            steered = SetThreadContext(host, &context) != 0;
        }
        ResumeThread(host);
        if (steered || !in_bank) return;
        SwitchToThread();
    }
}

static void win_arm64_futex_unlock(void *ctx) {
    (void)ctx;
    ReleaseSRWLockExclusive(&win_engine.lock);
}

static void win_arm64_futex_lock(void *ctx) {
    (void)ctx;
    AcquireSRWLockExclusive(&win_engine.lock);
}

static const KernelBlockHooks win_arm64_hooks = {
    .unlock_before_sleep = win_arm64_futex_unlock,
    .lock_after_sleep    = win_arm64_futex_lock,
    .ctx                 = NULL,
};

// The engine's side of the kernel's memory calls (core/task/exec_hooks.h): guest code is data to the
// host, and a change to guest memory drops the translations of its pages. Called with
// win_engine.lock held, as every system call is.
static void exec_no_op(void *backend) { (void)backend; }

static void exec_invalidate_code(void *backend, uint64_t start, size_t size) {
    aarch64_shadow_invalidate(backend, start, size);
}

static size_t exec_copy_out_code(void *backend, const GuestMemory *memory, const GuestRegion *region,
                                 GuestAddress dst, const void *src, size_t size) {
    return aarch64_shadow_copy_out(backend, memory, region, dst, src, size);
}

static const ExecHooks win_exec_hooks = {
    .invalidate = exec_invalidate_code,
    .host_block = exec_no_op,
    .host_unblock = exec_no_op,
    .copy_out = exec_copy_out_code,
};

// ---- Program images (host/win32/image.h) -----------------------------------------------------------

// Reserves the 4 GiB window that guest addresses below 4 GiB are redirected to, and makes
// guest_memory_data find them there. Only before guest code runs, as the engine bakes fixed_bias
// into every thread and translation.
static int open_low_window(void) {
    size_t size = (size_t)(WIN_GUARD_BYTES + WIN_LOW_WINDOW + WIN_GUARD_BYTES);
    unsigned char *reservation = VirtualAlloc(NULL, size, MEM_RESERVE, PAGE_NOACCESS);
    if (!reservation) return 0;
    win_engine.reservation = (uintptr_t)reservation;
    win_engine.reservation_size = size;
    win_engine.fixed_bias = (uintptr_t)reservation + WIN_GUARD_BYTES;
    win_engine.redirect_low_window = 1;
    GuestMemory *memory = &win_engine.image.memory;
    memory->fixed_start = 0;
    memory->fixed_end = WIN_LOW_WINDOW;
    memory->fixed_backing = (unsigned char *)win_engine.fixed_bias;
    return 1;
}

// WindowsLoader.place_fixed: a fixed-address program goes at its own address when Windows has left
// it free, else into the low window, which opens for the process's first program only.
static unsigned char *place_fixed(uint64_t low, size_t size) {
    if (!win_engine.redirect_low_window) {
        unsigned char *direct = VirtualAlloc((void *)(uintptr_t)low, size, MEM_RESERVE, PAGE_NOACCESS);
        if ((uintptr_t)direct == low) return direct;
        if (direct) VirtualFree(direct, 0, MEM_RELEASE);
        if (win_engine.started || !open_low_window()) return NULL;
    }
    if (low >= WIN_LOW_WINDOW || size > WIN_LOW_WINDOW - low) return NULL;
    return (unsigned char *)(win_engine.fixed_bias + low);
}

// WindowsLoader.prepare_vdso: the vDSO's clock reads the virtual counter, calibrated against the
// host clocks here.
static void calibrate_vdso(void *page, size_t size) {
    (void)size;
    uint64_t frequency = 0, count = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    int64_t monotonic[2] = {0}, realtime[2] = {0};
    windows_sample_clock(1, 0, monotonic);
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(count));
    windows_sample_clock(0, 0, realtime);
    guest_vdso_set_clock(page, frequency, count,
                         (uint64_t)monotonic[0] * UINT64_C(1000000000) + (uint64_t)monotonic[1],
                         (uint64_t)realtime[0] * UINT64_C(1000000000) + (uint64_t)realtime[1]);
}

static const WindowsLoader win_loader = {
    .machine = GUEST_AARCH64,
    .cpu = &win_engine.cpu,
    .vdso_trap = 0xd4000001u, // svc #0
    .place_fixed = place_fixed,
    .prepare_vdso = calibrate_vdso,
};

// The registers a program starts with: all zero but sp, at `entry`, which the thread runs next.
static void set_entry_state(WinThread *thread, GuestAddress entry, GuestAddress sp) {
    memset(&thread->arch.saved_v, 0, sizeof(thread->arch.saved_v));
    thread->start_pc = aarch64_shadow_load_context(&thread->arch, &(GuestContext){.sp = sp.value, .pc = entry.value});
    thread->arch.tls = 0;
}

// execve is core's (core/task/execve.h, refactor/35-exec-phases.md): its other threads end at their
// safe points or as their calls return (end_at_safe_point, aarch64_shadow_handle_syscall); this
// worker says how the image is built and replaced. On success the thread continues at
// thread->start_pc with the new program's registers.
typedef struct WorkerExec {
    WinThread *thread;
    WindowsImage candidate;
    GuestAddress entry, sp;
    // A program that needs the old one's addresses (a static program linked where this one is) is
    // built once the old one is gone, past the point of no return (windows_image_exec_overlaps).
    int deferred;
} WorkerExec;

// KernelExecHost.build: the new image beside the old one, whose stack it takes.
static int exec_build(void *context, KernelTask *task, KernelProgram *program) {
    (void)task;
    WorkerExec *exec = context;
    WindowsImage *image = &win_engine.image;
    exec->deferred = windows_image_exec_overlaps(program, image);
    if (exec->deferred) return 0;
    return windows_image_exec_build(&win_loader, program, image, &exec->candidate, &exec->entry, &exec->sp);
}

// KernelExecHost.replace: the engine forgets the old program's code, the new image replaces the old.
static int exec_replace(void *context, KernelTask *task, KernelProgram *program) {
    WorkerExec *exec = context;
    WindowsImage *image = &win_engine.image;
    for (size_t index = 0; index < image->memory.region_count; ++index)
        aarch64_shadow_invalidate(win_engine.shadow, image->memory.regions[index].start.value, (size_t)image->memory.regions[index].size);
    aarch64_shadow_invalidate(win_engine.shadow, image->memory.stack.start.value, (size_t)image->memory.stack.size);
    if (exec->deferred) {
        windows_image_exec_clear(image);
        int error = windows_image_exec_build(&win_loader, program, image, &exec->candidate, &exec->entry, &exec->sp);
        if (error) return error;
    }
    windows_image_exec_commit(image, &exec->candidate, &win_engine.program, program, &win_engine.mounts.table.vfs);
    win_engine.process.vdso_sigreturn = guest_vdso_arm64_sigreturn(image->vdso).value;
    exec->thread->guest.clear_tid = 0;
    set_entry_state(exec->thread, exec->entry, exec->sp);
    // The call ends in the new program's registers.
    aarch64_shadow_save_context(task->regs, &exec->thread->arch, exec->thread->start_pc);
    return 0;
}

static const KernelExecHost exec_host = {.build = exec_build, .replace = exec_replace};

static int64_t exec_guest(WinThread *thread, const uint64_t args[6]) {
    WorkerExec exec = {.thread = thread};
    return kernel_execve(&thread->guest.task, &win_engine.kernel_files, &win_engine.image.memory, args, &exec_host,
                         &exec);
}

// ---- System calls -------------------------------------------------------------------------------

static int64_t clone_thread(WinThread *parent, const uint64_t args[6]);


static int64_t win_operation(KernelTask *task, GuestOperation op, const uint64_t args[6]) {
    WinThread *thread = thread_of(task);
    GuestMemory *memory = &win_engine.image.memory;
    switch (op) {
    case GUEST_SET_TID_ADDRESS:
        if (args[0] && ((args[0] & 3) ||
                        guest_memory_prefix(memory, (GuestAddress){args[0]}, sizeof(uint32_t), GUEST_WRITE) !=
                            sizeof(uint32_t)))
            return -LINUX_EFAULT;
        thread->guest.clear_tid = args[0];
        return thread->guest.tid;
    case GUEST_CLONE_THREAD: return clone_thread(thread, args);
    case GUEST_EXECVE: return exec_guest(thread, args);
    case GUEST_BRK: return (int64_t)win_engine.image.brk;
    case GUEST_FUTEX:
        return kernel_futex_op(&win_engine.futex, memory, args, &win_arm64_hooks);
    case GUEST_CLOCK_GETTIME: case GUEST_CLOCK_GETRES: case GUEST_GETTIMEOFDAY:
        return linux_clock_operation(memory, op, args, windows_sample_clock);
    case GUEST_PIPE: {
        int fds[2];
        if (guest_memory_prefix(memory, (GuestAddress){args[0]}, sizeof(fds), GUEST_WRITE) != sizeof(fds))
            return -LINUX_EFAULT;
        int err = windows_pipe_create(&win_engine.files, args[1], &win_arm64_hooks, fds);
        if (err) return err;
        memcpy(guest_memory_data(memory, args[0]), fds, sizeof(fds));
        return 0;
    }
    case GUEST_SOCKETPAIR: {
        enum { LINUX_AF_UNIX = 1 };
        if (args[0] != LINUX_AF_UNIX) return -LINUX_EAFNOSUPPORT;
        if (args[2] != 0 && args[2] != LINUX_AF_UNIX) return -LINUX_EPROTONOSUPPORT;
        int fds[2];
        if (guest_memory_prefix(memory, (GuestAddress){args[3]}, sizeof(fds), GUEST_WRITE) != sizeof(fds))
            return -LINUX_EFAULT;
        int err = kernel_unix_socketpair_files(win_engine.instance.local.instance.unix_sockets, &win_engine.files,
                                               (uint32_t)args[1], fds);
        if (err) return err;
        memcpy(guest_memory_data(memory, args[3]), fds, sizeof(fds));
        return 0;
    }
    case GUEST_TIMERFD_CREATE:
        return kernel_timerfd_create(&win_engine.files, (int)(uint32_t)args[0], (unsigned)args[1]);
    case GUEST_TIMERFD_SET:
        return kernel_timerfd_settime_guest(&win_engine.files, memory, args);
    case GUEST_TIMERFD_GET:
        return kernel_timerfd_gettime_guest(&win_engine.files, memory, args);
    case GUEST_GETRANDOM: {
        size_t n = guest_memory_prefix(memory, (GuestAddress){args[0]}, (size_t)args[1], GUEST_WRITE);
        if (!n) return -LINUX_EFAULT;
        int err = windows_get_random(guest_memory_data(memory, args[0]), n);
        return err ? err : (int64_t)n;
    }
    case GUEST_MMAP:
        return windows_image_mmap(&win_loader, &win_engine.image, &win_engine.files, args);
    case GUEST_MPROTECT: {
        aarch64_shadow_invalidate(win_engine.shadow, args[0], (size_t)args[1]);
        return windows_mprotect(memory, &win_engine.image.allocations, args[0], args[1], args[2]);
    }
    case GUEST_MSYNC: return windows_msync(memory, &win_engine.image.allocations, args[0], args[1], args[2]);
    case GUEST_MUNMAP: {
        aarch64_shadow_invalidate(win_engine.shadow, args[0], (size_t)args[1]);
        return windows_munmap(memory, &win_engine.image.allocations, args[0], args[1]);
    }
    case GUEST_MREMAP: {
        if (args[1]) aarch64_shadow_invalidate(win_engine.shadow, args[0], (size_t)args[1]);
        return windows_mremap(memory, &win_engine.image.allocations, args);
    }
    case GUEST_MADVISE: {
        aarch64_shadow_invalidate(win_engine.shadow, args[0], (size_t)args[1]);
        return windows_madvise(memory, &win_engine.image.allocations, args[0], args[1], args[2]);
    }
    case GUEST_YIELD:
        SwitchToThread();
        return 0;
    default:
        return -LINUX_ENOSYS;
    }
}

// The process's files are on core's mount table (core/fd/sys_file.h): core answers every file system
// call, and the worker only says what is mounted where (host/win32/mounts.h).
static const GuestHost win_guest_host = {
    .usage = windows_usage,
    .clock = windows_sample_clock,
    .files = &win_engine.files,
    .kernel_files = &win_engine.kernel_files,
    .operation = win_operation,
    .events = &windows_fd_events,
};

static WinThread *alloc_thread_state(void) {
    WinThread *st = _aligned_malloc(sizeof(*st), 64);
    if (!st) return NULL;
    memset(st, 0, sizeof(*st));
    st->dispatch_stack = VirtualAlloc(NULL, WIN_DISPATCH_STACK_SIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!st->dispatch_stack) { _aligned_free(st); return NULL; }
    st->arch.dispatch_sp = (unsigned char *)st->dispatch_stack + WIN_DISPATCH_STACK_SIZE;
    st->arch.fixed_bias = win_engine.fixed_bias;
    aarch64_shadow_thread_attach(win_engine.shadow, &st->arch);
    return st;
}

static void free_thread_state(WinThread *st) {
    VirtualFree(st->dispatch_stack, 0, MEM_RELEASE);
    _aligned_free(st);
}

static DWORD WINAPI win_thread_entry(LPVOID param) {
    WinThread *st = param;
    AcquireSRWLockExclusive(&win_engine.lock);
    uintptr_t shadow = aarch64_shadow_enter_locked(win_engine.shadow, &st->arch, st->start_pc);
    ReleaseSRWLockExclusive(&win_engine.lock);
    if (!shadow) ExitProcess(139);
    aarch64_shadow_enter_asm(&st->arch, shadow);
}

// GUEST_CLONE_THREAD: core/ checked the flags and writes the tid words (core/task/sys_task.h); args
// are KernelCloneArgs. The child starts with the parent's registers at the call, which
// win_engine.lock keeps it from running before the call returns.
static int64_t clone_thread(WinThread *parent, const uint64_t args[6]) {
    WinThread *child = alloc_thread_state();
    if (!child) return -LINUX_ENOMEM;
    child->start_pc = aarch64_shadow_load_context(&child->arch, parent->guest.task.regs);
    child->arch.saved_x[0] = 0;
    if (args[1]) aarch64_set_guest_sp(&child->arch, args[1]); // attached: a window's host address
    child->arch.tls = (args[0] & KERNEL_CLONE_SETTLS) ? args[4] : parent->arch.tls;
    if (args[0] & KERNEL_CLONE_CHILD_CLEARTID) child->guest.clear_tid = args[3];
    uint32_t tid = windows_thread_add(&child->guest, &parent->guest, (uint32_t)args[5]); // the table's
    HANDLE native = CreateThread(NULL, 0, win_thread_entry, child, 0, NULL);
    if (!native) {
        windows_thread_remove(&child->guest);
        free_thread_state(child);
        return -LINUX_EAGAIN;
    }
    __atomic_store_n(&child->host, native, __ATOMIC_RELEASE);
    kernel_task_link(&child->guest.task); // under the worker's lock; it can be interrupted now
    return tid;
}

// The debugging switches (core/util/debug_options.h): the engine's (engine=threaded), the host's,
// the guest window's (core/instance/window_setting.h) and this file's.
static const DebugOptionInfo worker_debug_options[] = {
    {"shadow-stats", NULL, "print the engine's counters when a process ends"},
    {NULL, NULL, NULL},
};
const DebugOptionInfo *const instance_debug_options[] = {aarch64_shadow_debug_options, gdb_rsp_debug_options,
                                                         windows_memory_debug_options, window_debug_options,
                                                         worker_debug_options, NULL};
static const char *const sandboxes[] = {"appcontainer", "none", NULL};
const RunHost instance_host = {
    .platform = "linux/arm64", .sandboxes = sandboxes, .empty_root = true, .serial = true, .names = true,
};

static void dump_stats_if_enabled(void) {
    if (!debug_option("shadow-stats")) return;
    char line[1024];
    aarch64_shadow_format_stats(win_engine.shadow, line, sizeof(line));
    fprintf(stderr, "vmia stats: syscalls=%llu %s\n", (unsigned long long)win_engine.syscalls, line);
}

// The process ends with `status`, with win_engine.lock held: it leaves the instance's table, its
// files close, and the broker publishes the wait status with the final CPU times once the job
// reports that it has ended.
// Mirror: worker/win32_x86_64.c:exit_process
static _Noreturn void exit_process(unsigned status) {
    gdb_rsp_on_exit(NULL, (int)(status & 0xff) << 8); // a debugger's session hears of it (engine/shadow/gdb_rsp.h)
    dump_stats_if_enabled();
    kernel_ptable_begin_exit(&win_engine.instance.local.processes, win_engine.process.pid);
    guest_fd_table_close_all(&win_engine.files);
    windows_record_exit_usage(&win_engine.process);
    ExitProcess(status & 0xff);
}

// exit and exit_group, with win_engine.lock held. The thread's state stays allocated: its
// dispatch stack is the one this runs on.
static _Noreturn void exit_guest(WinThread *thread, GuestSyscallResult result) {
    if (result.exited == GUEST_EXIT_PROCESS) exit_process((unsigned)result.value);
    aarch64_shadow_thread_exit(&thread->arch);
    windows_thread_clear_tid(&thread->guest, &win_engine.futex);
    if (!windows_thread_remove(&thread->guest)) exit_process((unsigned)result.value);
    kernel_task_unlink(&thread->guest.task); // which wakes a freeze waiting for it
    HANDLE host = thread->host;
    __atomic_store_n(&thread->host, NULL, __ATOMIC_RELEASE); // out of the registry: no kick uses it
    if (host) CloseHandle(host);
    ReleaseSRWLockExclusive(&win_engine.lock);
    ExitThread(0);
}

// AArch64ShadowHost.ended: at its safe point, with win_engine.lock held, the thread's process ends it
// (another thread's execve).
static void end_at_safe_point(AArch64ThreadState *state) {
    exit_guest((WinThread *)state, (GuestSyscallResult){.exited = GUEST_EXIT_THREAD});
}

// The thread's system call, `next_pc` after its SVC. core/ runs it and ends it
// (kernel_syscall_exit) in a GuestContext of the thread's state: the result, a restart, signal
// handlers; the state and the pc to continue at come back from it. A successful execve set the
// state and pc of the new program itself.
uintptr_t aarch64_shadow_handle_syscall(AArch64ThreadState *arch_state, uint64_t next_pc) {
    WinThread *thread = (WinThread *)arch_state;
    KernelTask *task = &thread->guest.task;
    GuestContext regs;
    aarch64_shadow_save_context(&regs, arch_state, next_pc);
    GuestSyscall call = {
        .number = regs.x[8],
        .args = {regs.x[0], regs.x[1], regs.x[2], regs.x[3], regs.x[4], regs.x[5]},
        .regs = &regs,
    };

    AcquireSRWLockExclusive(&win_engine.lock);
    aarch64_shadow_leave_locked(arch_state);
    ++win_engine.syscalls;
    GuestSyscallResult result = linux_aarch64_syscall(task, &win_guest_host, &call);
    if (result.exited) exit_guest(thread, result);
    // A successful execve ends here too, in the new program's registers (exec_replace).
    if (kernel_syscall_exit(task, call.number, result.value))
        kernel_signal_park(task, &regs); // the process is frozen (kernel_signal_freeze)
    task->regs = NULL;
    // Another thread's execve ends this one (kernel_exec_end_threads), or its own failed past the
    // point of no return.
    if (task->exiting) exit_guest(thread, (GuestSyscallResult){.exited = GUEST_EXIT_THREAD});
    uint64_t pc = aarch64_shadow_load_context(arch_state, &regs);
    uintptr_t shadow = aarch64_shadow_enter_locked(win_engine.shadow, arch_state, pc);
    ReleaseSRWLockExclusive(&win_engine.lock);
    if (!shadow) fatal_stop(pc, pc, 139, "invalid continuation PC");
    return shadow;
}

// AArch64ShadowHost.fault: a fault of a guest window's thread at its safe point, at the guest's
// address (aarch64_shadow_fault_address): SIGSEGV, SEGV_ACCERR where a mapping of the guest's holds
// the address, else SEGV_MAPERR, as Linux raises it.
static void raise_window_fault(AArch64ThreadState *state, int signal, int code, uint64_t guest_address) {
    enum { SEGV_MAPERR_ = 1, SEGV_ACCERR_ = 2 };
    size_t index = 0;
    if (signal == 11) code = guest_memory_region_near(&win_engine.image.memory, guest_address, &index) ||
                                     guest_address - win_engine.image.memory.stack.start.value <
                                         win_engine.image.memory.stack.size
                                 ? SEGV_ACCERR_ : SEGV_MAPERR_;
    LinuxSignalfdSiginfo fault = {.ssi_signo = (uint32_t)signal, .ssi_code = code, .ssi_addr = guest_address};
    KernelTask *task = task_of_state(state);
    kernel_signal_post(task->process, task, HOST_SIGNAL_THREAD, &fault);
}

static LONG CALLBACK win_veh_handler(PEXCEPTION_POINTERS info) {
    DWORD code = info->ExceptionRecord->ExceptionCode;
    const GuestWindow *window = windows_window_view(&win_engine.window);
    if (code == EXCEPTION_ACCESS_VIOLATION && info->ExceptionRecord->NumberParameters >= 2) {
        uintptr_t raw = info->ExceptionRecord->ExceptionInformation[1];
        // A page of a chunked guest window's tables that translated code read first: made, and the
        // read goes again (arch/window.h).
        if (window && windows_window_table_fault(&win_engine.window, raw)) return EXCEPTION_CONTINUE_EXECUTION;
        if (info->ExceptionRecord->ExceptionInformation[0] == 1) {
            uint64_t gaddr = window ? (guest_window_holds(window, raw) ? guest_window_guest(window, raw) : raw)
                             : (win_engine.redirect_low_window && raw >= win_engine.reservation &&
                                raw < win_engine.reservation + win_engine.reservation_size)
                                 ? (uint64_t)(raw - win_engine.fixed_bias) : (uint64_t)raw;
            AcquireSRWLockExclusive(&win_engine.lock);
            int watched = aarch64_shadow_write_fault(win_engine.shadow, gaddr, NULL);
            ReleaseSRWLockExclusive(&win_engine.lock);
            if (watched) return EXCEPTION_CONTINUE_EXECUTION;
        }
        // In a guest window, a fault of translated code is the guest's, whose address the engine
        // finds at the thread's safe point (aarch64_shadow_defer_fault), where x28 holds its state.
        uint64_t guest_pc;
        CONTEXT *context = info->ContextRecord;
        if (window && aarch64_shadow_find(win_engine.shadow, (uintptr_t)context->Pc, &guest_pc)) {
            AArch64ThreadState *state = (AArch64ThreadState *)(uintptr_t)context->X28;
            aarch64_shadow_defer_fault(state, 11, 1, raw);
            state->trap_arg = guest_pc;
            context->Pc = (DWORD64)(uintptr_t)aarch64_shadow_async_signal_trampoline;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

// ---- Start (host/win32/worker.h) -------------------------------------------------------------------

static int reject(const char *message) {
    fprintf(stderr, "vmia: %s\n", message);
    return 125;
}

static int64_t win_vfs_pid(void) { return win_engine.process.pid; }
static int64_t win_vfs_ppid(void) { return windows_instance_parent(&win_engine.instance, win_engine.process.pid); }

// What of win_engine.process is the instance's (host/win32/instance.h).
static const WindowsInstanceMember instance_member = {
    .process = &win_engine.process, .memory = &win_engine.image.memory, .futex = &win_engine.futex,
    .futex_words = &win_engine.futex_words, .mounts = &win_engine.mounts};

// The process, with nothing in it yet but its part in the instance `options` name (start_guest,
// restore_guest). NULL, or what failed.
static const char *open_process(const WindowsWorkerOptions *options) {
    win_engine.process = (KernelProcess){
        .machine = GUEST_AARCH64, .abi = &guest_abi_aarch64, .memory = &win_engine.image.memory,
        .guest_host = &win_guest_host};
    win_engine.process.locks.host = &win_arm64_hooks; // KERNEL_LOCKS_HOST: win_engine.lock
    if (windows_instance_open(&win_engine.instance, options->instance, options->broker, &instance_member,
                              &win_arm64_hooks))
        return "cannot set up the process's instance";
    if (windows_signals_init(&win_engine.process, &win_arm64_hooks, NULL)) return "cannot set up signals";
    windows_threads_set_kick(kick_thread);
    // A guest window's (window_memory.h): its code, its threads' x27 and SP, its faults.
    shadow_host.window = windows_window_view(&win_engine.window);
    shadow_host.fault = shadow_host.window ? raise_window_fault : NULL;
    if (!(win_engine.shadow = aarch64_shadow_init(&shadow_host))) return "cannot start the engine";
    int gdb_port = gdb_rsp_port();
    if (gdb_port < 0) return "--debug gdb=PORT: not a port";
    if (gdb_port > 0 && aarch64_shadow_gdb_init(win_engine.shadow, gdb_port, 2) != 0)
        return "cannot start the GDB/LLDB server (--debug gdb)";
    return NULL;
}

static void thread_state(void *host, KernelTask *task, uint64_t *tls, uint64_t *clear_child_tid) {
    (void)host;
    WinThread *thread = thread_of(task);
    *tls = thread->arch.tls;
    *clear_child_tid = thread->guest.clear_tid;
}

static const WindowsSnapshotProcess snapshot_process = {
    .process = &win_engine.process, .files = &win_engine.kernel_files, .image = &win_engine.image,
    .proc = &win_engine.mounts.table.vfs.proc, .program = &win_engine.program, .cpu = &win_engine.cpu,
    .isa = &win_engine.isa, .thread_state = thread_state};

// The process's first thread runs guest code from its start_pc, the others started already
// (waiting for win_engine.lock, which this holds); and the control channel answers. Returns only
// if it cannot.
static int run_main_thread(WinThread *main_thread, const WindowsWorkerOptions *options) {
    if (!AddVectoredExceptionHandler(1, win_veh_handler)) return reject("cannot register the write-watch handler");
    exec_hooks_set(&win_engine.image.memory, &win_exec_hooks, win_engine.shadow);
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &main_thread->host,
                         THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION,
                         FALSE, 0))
        return reject("cannot open the guest's first thread");
    kernel_task_link(&main_thread->guest.task);
    if (windows_snapshot_join(windows_process_table_section(), &snapshot_process, options->control != INVALID_HANDLE_VALUE))
        return reject("cannot join the session checkpoint coordinator");
    if (windows_snapshot_control(options->control, &snapshot_process, NULL)) return reject("cannot start the control channel");
    win_engine.started = 1;
    uint64_t pc = main_thread->start_pc;
    if (gdb_rsp_active()) {
        aarch64_shadow_gdb_stop_locked(win_engine.shadow, &main_thread->arch, &pc, 5, 0, &main_thread->guest.task);
    }
    uintptr_t shadow_entry = aarch64_shadow_enter_locked(win_engine.shadow, &main_thread->arch, pc);
    ReleaseSRWLockExclusive(&win_engine.lock);
    if (!shadow_entry) fatal_stop(pc, pc, 139, "cannot translate entry");
    aarch64_shadow_enter_asm(&main_thread->arch, shadow_entry);
}

// ---- Snapshots (core/snapshot/snapshot.h, refactor/11-snapshot.md) ----------------------------------------
//
// As the x64 shadow worker's (worker/win32_x86_64.c), through the same shared code (host/win32/snapshot.h):
// the control channel freezes every thread where it reaches the kernel (handle_syscall) or at its
// safe point, which a kick steers it to (kick_thread, aarch64_shadow_handle_async_signal); `vmia restore
// FILE` continues a process this worker or the macOS worker froze. Only the registers are the
// engine's (aarch64_shadow_thread_restore). A fixed-address program whose addresses Windows had
// taken runs from the low window (place_fixed), which a restore does not open: its snapshot is
// refused ("a mapping of the snapshot lies outside the guest's window"), as on the x64 worker.

// The threads of the process being restored, the first one first.
static KernelSnapshotRestoredThreads restoring;

// KernelSnapshotRestore.thread: a thread of the registry with the snapshot's tid, not running.
// Mirror: worker/win32_x86_64.c:restore_thread
static int restore_thread(KernelSnapshotRestore *restore, const KernelSnapshotThreadRecord *record, KernelTask **task) {
    (void)restore;
    WinThread *thread = alloc_thread_state();
    if (!thread) return -LINUX_ENOMEM;
    if (kernel_snapshot_threads_add(&restoring, thread, record)) {
        free_thread_state(thread);
        return -LINUX_ENOMEM;
    }
    if (restoring.count == 1) {
        windows_threads_start(&thread->guest, &win_engine.process);
        thread->guest.tid = record->tid; // the process's first thread may have ended before
    } else {
        windows_thread_add(&thread->guest, &((WinThread *)restoring.threads[0].thread)->guest, record->tid);
    }
    thread->arch.tls = record->tls;
    thread->guest.clear_tid = record->clear_child_tid;
    *task = &thread->guest.task;
    return 0;
}

// Continues the process the snapshot `options->snapshot` holds, with win_engine.lock held. Returns
// only if it cannot.
// Mirror: worker/win32_x86_64.c:restore_guest
static int restore_guest(const WindowsWorkerOptions *options) {
    const char *failure = open_process(options);
    if (failure) return reject(failure);
    char message[320];
    failure = windows_snapshot_restore_member(options->snapshot, options->snapshot_index, &snapshot_process,
                                              options->remap, &aarch64_isa_translator, restore_thread, &restoring,
                                              &win_engine.isa, message, sizeof(message));
    if (failure) return reject(failure);
    guest_cpu_features_text(&win_engine.cpu, win_engine.cpu_features, sizeof(win_engine.cpu_features));
    for (size_t index = 0; index < restoring.count; ++index) {
        WinThread *thread = restoring.threads[index].thread;
        if (aarch64_shadow_thread_restore(&thread->arch, restoring.threads[index].regs,
                                          restoring.threads[index].regs_size, thread->arch.tls, &thread->start_pc))
            return reject("cannot restore the snapshot: a thread's registers are damaged");
    }
    WinThread *main_thread = restoring.threads[0].thread;
    for (size_t index = 1; index < restoring.count; ++index) {
        WinThread *thread = restoring.threads[index].thread;
        HANDLE native = CreateThread(NULL, 0, win_thread_entry, thread, 0, NULL); // waits for the lock
        if (!native) return reject("cannot start a thread of the snapshot");
        __atomic_store_n(&thread->host, native, __ATOMIC_RELEASE);
        kernel_task_link(&thread->guest.task);
    }
    windows_instance_receive(&win_engine.instance, &win_engine.process); // what was sent before too
    kernel_snapshot_threads_release(&restoring);
    return run_main_thread(main_thread, options);
}

// Runs win_engine.program, prepared, as the process's first program, with win_engine.lock held.
// Returns only if it cannot.
static int start_guest(const WindowsWorkerOptions *options) {
    GuestMemory *memory = &win_engine.image.memory;
    size_t page = memory->page_size;
    // Guest addresses (in a guest window, guest_memory_data has the host's).
    unsigned char *stack = windows_guest_alloc(memory, 0, page + WIN_GUEST_STACK_SIZE, MEM_RESERVE | MEM_COMMIT,
                                               PAGE_READWRITE);
    DWORD previous;
    if (!stack || !VirtualProtect(guest_memory_data(memory, (uintptr_t)stack), page, PAGE_NOACCESS, &previous))
        return reject("cannot allocate the guest stack");
    stack += page; // below it, a guard page
    memory->stack = (GuestRegion){.start = {(uintptr_t)stack}, .size = WIN_GUEST_STACK_SIZE, .permissions = GUEST_READ | GUEST_WRITE};
    GuestAddress entry, sp;
    int error = windows_image_build(&win_loader, &win_engine.program, &win_engine.image,
                                    guest_memory_data(memory, (uintptr_t)stack), &entry, &sp);
    if (error == -LINUX_E2BIG) return reject("guest arguments exceed stack capacity");
    if (error) return reject("cannot load the program into the AArch64 guest");

    const char *failure = open_process(options);
    if (failure) return reject(failure);
    win_engine.process.vdso_sigreturn = guest_vdso_arm64_sigreturn(win_engine.image.vdso).value;
    if (kernel_signal_set_cpu(&win_engine.process, &win_engine.cpu)) return reject("the guest's CPU has no signal frame layout");
    WinThread *main_thread = alloc_thread_state(); // after the program decided fixed_bias
    if (!main_thread) return reject("cannot allocate the main thread");
    main_thread->guest.task.process = &win_engine.process;
    if (windows_instance_join(&win_engine.instance, &main_thread->guest.task, 0, &win_engine.program.exec))
        return reject("cannot add the process to its instance");
    windows_threads_start(&main_thread->guest, &win_engine.process);
    windows_instance_receive(&win_engine.instance, &win_engine.process);
    set_entry_state(main_thread, entry, sp);
    return run_main_thread(main_thread, options);
}

int windows_run_worker(const WindowsWorkerOptions *options) {
    int restoring_snapshot = options->snapshot != INVALID_HANDLE_VALUE;
    if (!restoring_snapshot && !options->argc) return reject("worker requires a guest program");
    // The switches first, which the launcher has checked: everything after may read one.
    if (debug_options_set((const char *const *)options->debug, options->debugc, instance_debug_options))
        return reject("unknown debugging switch");
    if (options->instance == INVALID_HANDLE_VALUE || !options->broker) return reject("worker requires its instance");
    linux_trace_set_mask(linux_trace_parse(options->trace));
    if (kernel_identity_setup(options->user, options->allow_setuid ? "1" : NULL))
        return reject("--user takes UID or UID:GID");
    const char *setting_error = windows_instance_configure(&win_engine.instance, options->egress, options->dns);
    if (setting_error) return reject(setting_error);
    // The CPU the guest is shown: a named baseline is also its instruction set, which the
    // translator holds it to (arch/aarch64/insn_isa.h).
    int baseline = options->cpu ? guest_cpu_baseline_parse(GUEST_AARCH64, options->cpu)
                                : (int)guest_cpu_default_baseline(GUEST_AARCH64);
    if (baseline < 0) return reject("unknown CPU baseline");
    const char *cpu_failure = guest_isa_choose(&aarch64_isa_translator, (GuestCpuBaseline)baseline, &win_engine.cpu,
                                               &win_engine.isa, NULL);
    if (cpu_failure) return reject(cpu_failure);
    guest_cpu_features_text(&win_engine.cpu, win_engine.cpu_features, sizeof(win_engine.cpu_features));
    if (options->insn_policy) return reject("--insn-policy sets the x86-64 engine's policy");
    InitializeSRWLock(&win_engine.lock);
    // Held until the guest runs: opening the program can block, which drops it (win_arm64_hooks).
    AcquireSRWLockExclusive(&win_engine.lock);
    kernel_futex_init(&win_engine.futex);

    guest_fd_table_init(&win_engine.files);
    windows_events_init(&win_engine.files, &win_engine.lock, NULL);
    const char *failure = windows_image_set_page_size(&win_engine.image, &guest_abi_aarch64);
    // --debug window (core/instance/window_setting.h, window_memory.h), an experiment off by
    // default: the guest's memory in a guest window, before any of it is mapped. --debug window-fork
    // changes nothing: this worker runs one guest process, and forks none.
    WindowSetting window;
    if (!failure) failure = window_setting_from_debug(&window);
    if (!failure) failure = windows_window_open(&win_engine.window, &window);
    win_engine.image.memory.window = windows_window_view(&win_engine.window);
    if (!failure) failure = windows_mounts_from_options(&win_engine.mounts, options);
    if (!failure)
        failure = windows_mounts_mount(&win_engine.mounts, &win_engine.kernel_files, &win_engine.files, GUEST_AARCH64,
                                       &win_engine.image.memory, win_vfs_pid, win_vfs_ppid, &win_arm64_hooks);
    if (failure) return reject(failure);
    win_engine.mounts.table.vfs.proc.cpu_features = win_engine.cpu_features;
    // The snapshot has the descriptors, the standard streams among them, and the CPU.
    if (restoring_snapshot) return restore_guest(options);
    if (windows_files_install_standard(&win_engine.files, &win_arm64_hooks))
        return reject("cannot duplicate worker standard streams");
    int error = windows_image_open_program(&win_loader, options, &win_engine.kernel_files, &win_engine.mounts.table.vfs,
                                           &win_engine.program);
    if (error) {
        char words[48];
        fprintf(stderr, "vmia: cannot run %s: %s\n", options->argv[0], windows_image_open_failure(error, words));
        return 125;
    }
    return start_guest(options);
}

// This worker does not fork (GUEST_FORK is ENOSYS), so no snapshot is ever made for a child of it.
int windows_run_fork(HANDLE section) {
    CloseHandle(section);
    return reject("the AArch64 worker cannot start fork children");
}

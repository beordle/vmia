// The AArch64 Windows worker (Windows on ARM64): the AArch64 shadow engine (engine/shadow/aarch64.h)
// on Windows, as the engine of the Windows worker (host/win32/guest.h), which does everything else,
// as it does for the x86-64 one (host/win32/shadow_x86_64.c).
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "guest.h"
#include "core/instance/launch.h"
#include "memory.h"
#include "window_memory.h"
#include "win_hal.h"
#include "abi/aarch64/context.h"
#include "host/win32/errno_map.h"
#include "../../engine/shadow/gdb_rsp.h"
#include "core/event/kernel_lock.h"
#include "core/task/exec_hooks.h"
#include "core/task/signal.h"
#include "core/task/vdso.h"
#include "core/host_sync.h"
#include "core/task/clock.h"
#include "core/util/debug_options.h"
#include "arch/aarch64/insn_isa.h"
#include "engine/shadow/aarch64.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    WIN_GUARD_BYTES = 64 * 1024,
    WIN_LOW_WINDOW = UINT64_C(1) << 32,
    WIN_DISPATCH_STACK_SIZE = 1 << 18,
};

// A guest thread's state in the engine, and the thread it is of.
struct WindowsEngineThread {
    AArch64ThreadState arch; // first: an AArch64ThreadState * is its WindowsEngineThread *
    WindowsThread *owner;
    // Where the thread enters translated code next, until it does (engine/shadow/aarch64.h).
    uint64_t start_pc;
    int first_stop;
};

// The engine of the guest's address space. The worker runs one guest process in its host process
// (it has no engine->space_fork): one engine.
struct WindowsEngineSpace {
    AArch64ShadowSpace *shadow;
    KernelProcess *process;
};

static struct {
    WindowsEngineSpace space;
    // The engine's own lock, a leaf under the kernel's (engine_lock), and what a thread that waits
    // for another's translation sleeps on (wait_engine).
    SRWLOCK lock, wait_lock;
    CONDITION_VARIABLE translated;
    uint64_t wakes;
    // Guest addresses below 4 GiB are at fixed_bias + address on the host when redirect_low_window
    // is set: a fixed-address program whose own addresses Windows has taken runs from the
    // reservation [reservation, reservation + reservation_size) (place_fixed).
    uintptr_t reservation;
    size_t reservation_size;
    uintptr_t fixed_bias;
    int redirect_low_window;
    int started; // guest code runs: fixed_bias and redirect_low_window no longer change
    // --debug gdb=PORT: the first program waits for the debugger before its first instruction.
    int gdb_first_stop;
    uint64_t syscalls;
    // The CPU the guest is shown (abi/cpu_model.h) and the instruction set it is held to
    // (abi/isa_policy.h, arch/aarch64/insn_isa.h), chosen at start (--cpu).
    GuestCpuModel cpu;
    GuestIsaPolicy isa;
} arm = {.lock = SRWLOCK_INIT, .wait_lock = SRWLOCK_INIT, .translated = CONDITION_VARIABLE_INIT};

static void fatal_stop(uint64_t guest_pc, uint64_t fault_addr, int code, const char *reason) __attribute__((noreturn));
static void fatal_stop(uint64_t guest_pc, uint64_t fault_addr, int code, const char *reason) {
    fprintf(stderr, "vmia: stopped at %#llx (address %#llx): %s\n",
            (unsigned long long)guest_pc, (unsigned long long)fault_addr, reason);
    windows_guest_crash((unsigned)code);
}

// ---- The engine's host lock (AArch64ShadowHost.lock) ----------------------------------------------
//
// The read side of `mm` of the guest process, so that its address space stays as it is while the
// engine reads its code and sets its pages' protection, and then the engine's own lock, a leaf: the
// engine takes no kernel lock while it holds it (host/darwin/fixed_native.c does the same on macOS).
// A thread whose kernel locks keep the address space as it is already (KERNEL_HELD_MEMORY: a system
// call's, a safe point's) takes `mm` no more: a read lock of `mm` after `files` would be out of
// order, and a second read lock may wait for a writer that waits for the first. What a thread took,
// it lets go of (held_mm), whatever it holds by then.

static _Thread_local KernelRwLock *held_mm;

static KernelRwLock *engine_mm(void) {
    const KernelTask *task = kernel_current;
    if (task && (task->locks_held & KERNEL_HELD_MEMORY)) return NULL;
    KernelProcess *process = arm.space.process;
    return process ? &process->locks.mm : NULL;
}

static void lock_engine(void) {
    KernelRwLock *mm = engine_mm();
    if (mm) {
        kernel_rwlock_read_lock(mm);
        kernel_mm_external_held(1);
    }
    AcquireSRWLockExclusive(&arm.lock);
    held_mm = mm;
}

static void unlock_engine(void) {
    KernelRwLock *mm = held_mm;
    held_mm = NULL;
    ReleaseSRWLockExclusive(&arm.lock);
    if (mm) {
        kernel_mm_external_held(-1);
        kernel_rwlock_read_unlock(mm);
    }
}

static int trylock_engine(void) {
    KernelRwLock *mm = engine_mm();
    if (mm && !kernel_rwlock_try_read_lock(mm)) return 0;
    if (!TryAcquireSRWLockExclusive(&arm.lock)) {
        if (mm) kernel_rwlock_read_unlock(mm);
        return 0;
    }
    if (mm) kernel_mm_external_held(1);
    held_mm = mm;
    return 1;
}

// Waits for another thread's translation with all of the host lock let go: a thread that keeps
// `mm` while it waits could hold up a writer that the translating thread, which takes `mm` again
// before it publishes, then waits behind.
static void wait_engine(void) {
    AcquireSRWLockExclusive(&arm.wait_lock);
    uint64_t seen = arm.wakes;
    unlock_engine();
    while (arm.wakes == seen) SleepConditionVariableSRW(&arm.translated, &arm.wait_lock, INFINITE, 0);
    ReleaseSRWLockExclusive(&arm.wait_lock);
    lock_engine();
}

static void wake_engine(void) {
    AcquireSRWLockExclusive(&arm.wait_lock);
    ++arm.wakes;
    WakeAllConditionVariable(&arm.translated);
    ReleaseSRWLockExclusive(&arm.wait_lock);
}

// The engine's lock alone, for what of its state reads no guest memory (a thread's attachment and
// end, execve's reset): the thread may hold the address space for writing.
static void lock_engine_state(void) { AcquireSRWLockExclusive(&arm.lock); }
static void unlock_engine_state(void) { ReleaseSRWLockExclusive(&arm.lock); }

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
    return VirtualProtect(guest_memory_data(arm.space.process->memory, guest_address), size,
                          writable ? PAGE_READWRITE : PAGE_READONLY, &old_prot) ? 0 : -1;
}

static KernelTask *task_of_state(AArch64ThreadState *state) {
    return &((WindowsEngineThread *)state)->owner->guest.task;
}

static void fatal_signal(uint64_t guest_pc, uint64_t address, int signal, const char *reason) __attribute__((noreturn));
static void fatal_signal(uint64_t guest_pc, uint64_t address, int signal, const char *reason) {
    fatal_stop(guest_pc, address, 128 + signal, reason);
}

// AArch64ShadowHost.safe_point: the worker's (windows_guest_safe_point). A fault of a guest
// window's thread, at the guest's address (aarch64_shadow_fault_address), is SIGSEGV with
// SEGV_ACCERR where a mapping of the guest's holds the address, else SEGV_MAPERR, as Linux raises
// it: the mappings are read under the SIGNAL class's locks, which the safe point holds on.
static void safe_point(AArch64ThreadState *state, GuestContext *regs, const KernelGuestFault *fault) {
    WindowsThread *owner = ((WindowsEngineThread *)state)->owner;
    KernelGuestFault raised;
    fault = aarch64_shadow_classify_window_fault(arm.space.process->memory, task_of_state(state), fault, &raised);
    windows_guest_safe_point(owner, regs, fault);
}

// Code translated from shared mappings is not watched yet (no protect_shared): pending a run of
// the aarch64 cases on Windows ARM64 hardware (runtime/refactor/19-layout.md 2.1). The memory and a
// guest window's are set as the engine opens (space_open).
static AArch64ShadowHost shadow_host = {
    .monotonic_ns = host_clock_monotonic_ns, // the engine's pace: the host's clock
    .fixed_bias = &arm.fixed_bias,
    .redirect_low_window = &arm.redirect_low_window,
    .cpu = &arm.cpu,
    .isa = &arm.isa,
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
    .safe_point = safe_point,
};

// ---- Kicks: a thread in translated code to its safe point --------------------------------------
//
// WindowsGuestEngine.kick: SuspendThread, GetThreadContext, and where the thread is at the start of
// a guest instruction's translation (aarch64_shadow_find_exact), SetThreadContext to the async
// signal trampoline with that guest pc (engine/shadow/aarch64.h). The same steering as macOS's
// interrupt_guest in a host signal handler (host/darwin/fixed_native.c). A thread that is not in
// translated code reaches the kernel by itself, or goes back into translated code, where the next
// kick (kernel_signal_stop_others kicks every 10 ms) finds it; one in translated code between two
// instruction starts is tried again until it reaches one.
static void kick_thread(WindowsThread *thread) {
    enum { KICK_ATTEMPTS = 200 };
    HANDLE host = __atomic_load_n(&thread->host, __ATOMIC_ACQUIRE);
    if (!host) return;
    for (int attempt = 0; attempt < KICK_ATTEMPTS; ++attempt) {
        if (SuspendThread(host) == (DWORD)-1) return;
        CONTEXT context = {.ContextFlags = CONTEXT_CONTROL};
        int in_bank = 0, steered = 0;
        uint64_t guest_pc;
        if (GetThreadContext(host, &context) &&
            aarch64_shadow_find_exact(arm.space.shadow, (uintptr_t)context.Pc, &guest_pc, &in_bank)) {
            thread->engine->arch.trap_arg = guest_pc;
            context.Pc = (DWORD64)(uintptr_t)aarch64_shadow_async_signal_trampoline;
            steered = SetThreadContext(host, &context) != 0;
        }
        ResumeThread(host);
        if (steered || !in_bank) return;
        SwitchToThread();
    }
}

// ---- Faults ---------------------------------------------------------------------------------------

static LONG CALLBACK win_veh_handler(PEXCEPTION_POINTERS info) {
    DWORD code = info->ExceptionRecord->ExceptionCode;
    const GuestWindow *window = arm.space.process ? arm.space.process->memory->window : NULL;
    if (code == EXCEPTION_ACCESS_VIOLATION && info->ExceptionRecord->NumberParameters >= 2) {
        uintptr_t raw = info->ExceptionRecord->ExceptionInformation[1];
        // A page of a chunked guest window's tables that translated code read first: made, and the
        // read goes again (arch/window.h).
        if (window && windows_window_table_fault(windows_window_of(window), raw)) return EXCEPTION_CONTINUE_EXECUTION;
        // A page of a mapping of a tmpfs file that its section only reserves: core holds it, or the
        // access is SIGBUS (windows_memory_touch). The read side of `mm`, unless the thread holds
        // it (the engine reading code it translates, a system call's copy).
        int touched = 0;
        if (arm.space.process && windows_view_reserved(raw)) {
            ULONG_PTR operation = info->ExceptionRecord->ExceptionInformation[0];
            unsigned access = operation == 1 ? GUEST_WRITE : operation == 8 ? GUEST_EXEC : GUEST_READ;
            KernelRwLock *mm = held_mm ? NULL : engine_mm();
            if (mm) kernel_rwlock_read_lock(mm);
            touched = windows_memory_touch(arm.space.process->instance, arm.space.process->memory, raw, access);
            if (mm) kernel_rwlock_read_unlock(mm);
            if (touched > 0) return EXCEPTION_CONTINUE_EXECUTION;
        }
        if (info->ExceptionRecord->ExceptionInformation[0] == 1) {
            uint64_t gaddr = window ? (guest_window_holds(window, raw) ? guest_window_guest(window, raw) : raw)
                             : (arm.redirect_low_window && raw >= arm.reservation &&
                                raw < arm.reservation + arm.reservation_size)
                                 ? (uint64_t)(raw - arm.fixed_bias) : (uint64_t)raw;
            lock_engine();
            int watched = aarch64_shadow_write_fault(arm.space.shadow, gaddr, NULL);
            unlock_engine();
            if (watched) return EXCEPTION_CONTINUE_EXECUTION;
        }
        // In a guest window, a fault of translated code is the guest's, whose address the engine
        // finds at the thread's safe point (aarch64_shadow_defer_fault), where x28 holds its state.
        uint64_t guest_pc;
        CONTEXT *context = info->ContextRecord;
        if (window && aarch64_shadow_find(arm.space.shadow, (uintptr_t)context->Pc, &guest_pc)) {
            AArch64ThreadState *state = (AArch64ThreadState *)(uintptr_t)context->X28;
            // SIGBUS, BUS_ADRERR for a page of a file it cannot hold; else SIGSEGV, SEGV_MAPERR.
            if (touched < 0) aarch64_shadow_defer_fault(state, 7, 2, raw);
            else aarch64_shadow_defer_fault(state, 11, 1, raw);
            state->trap_arg = guest_pc;
            context->Pc = (DWORD64)(uintptr_t)aarch64_shadow_async_signal_trampoline;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

// ---- Program images (host/win32/image.h) -----------------------------------------------------------

// Reserves the 4 GiB window that guest addresses below 4 GiB are redirected to, and makes
// guest_memory_data find them there. Only before guest code runs, as the engine bakes fixed_bias
// into every thread and translation.
static int open_low_window(GuestMemory *memory) {
    size_t size = (size_t)(WIN_GUARD_BYTES + WIN_LOW_WINDOW + WIN_GUARD_BYTES);
    unsigned char *reservation = VirtualAlloc(NULL, size, MEM_RESERVE, PAGE_NOACCESS);
    if (!reservation) return 0;
    arm.reservation = (uintptr_t)reservation;
    arm.reservation_size = size;
    arm.fixed_bias = (uintptr_t)reservation + WIN_GUARD_BYTES;
    arm.redirect_low_window = 1;
    memory->fixed_start = 0;
    memory->fixed_end = WIN_LOW_WINDOW;
    memory->fixed_backing = (unsigned char *)arm.fixed_bias;
    return 1;
}

// WindowsLoader.place_fixed: a fixed-address program goes at its own address when Windows has left
// it free, else into the low window, which opens for the process's first program only.
static unsigned char *place_fixed(GuestMemory *memory, uint64_t low, size_t size) {
    if (!arm.redirect_low_window) {
        unsigned char *direct = VirtualAlloc((void *)(uintptr_t)low, size, MEM_RESERVE, PAGE_NOACCESS);
        if ((uintptr_t)direct == low) return direct;
        if (direct) VirtualFree(direct, 0, MEM_RELEASE);
        if (arm.started || !open_low_window(memory)) return NULL;
    }
    if (low >= WIN_LOW_WINDOW || size > WIN_LOW_WINDOW - low) return NULL;
    return (unsigned char *)(arm.fixed_bias + low);
}

// WindowsLoader.prepare_vdso: the vDSO's clock reads the virtual counter, calibrated against the
// host clocks here.
static void calibrate_vdso(void *page, size_t size) {
    (void)size;
    uint64_t frequency = 0, count = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    int64_t monotonic[2] = {0}, realtime[2] = {0};
    host_clock_sample(1, 0, monotonic);
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(count));
    host_clock_sample(0, 0, realtime);
    guest_vdso_set_clock(page, frequency, count,
                         (uint64_t)monotonic[0] * UINT64_C(1000000000) + (uint64_t)monotonic[1],
                         (uint64_t)realtime[0] * UINT64_C(1000000000) + (uint64_t)realtime[1]);
}

static uint64_t vdso_sigreturn(GuestAddress vdso) { return guest_vdso_arm64_sigreturn(vdso).value; }

// ---- System calls -------------------------------------------------------------------------------

// The thread goes into translated code at `pc` with no lock held. Never returns.
__attribute__((noreturn)) static void enter_guest(WindowsEngineThread *thread, uint64_t pc) {
    lock_engine();
    if (arm.gdb_first_stop) {
        arm.gdb_first_stop = 0;
        aarch64_shadow_gdb_stop_locked(arm.space.shadow, &thread->arch, &pc, 5, 0, task_of_state(&thread->arch));
    }
    uintptr_t shadow = aarch64_shadow_enter_locked(arm.space.shadow, &thread->arch, pc);
    unlock_engine();
    if (!shadow) fatal_stop(pc, pc, 139, "invalid continuation PC");
    arm.started = 1;
    aarch64_shadow_enter_asm(&thread->arch, shadow);
}

// The thread's system call, `next_pc` after its SVC: the worker's (windows_guest_syscall), in a
// GuestContext of the thread's state, which comes back from it (a successful execve's: the new
// program's, thread_context). Out of translated code the thread holds no lock:
// the dispatcher takes the ones the call's class names.
uintptr_t aarch64_shadow_handle_syscall(AArch64ThreadState *arch_state, uint64_t next_pc) {
    WindowsEngineThread *thread = (WindowsEngineThread *)arch_state;
    uint64_t nr = arch_state->saved_x[8];
    int parked_fast = 0;
    if (nr != 220 && nr != 435 && nr != 221 && nr != 139 && nr != 93 && nr != 94)
        parked_fast = aarch64_shadow_park_fast(arm.space.shadow, arch_state);
    if (!parked_fast) {
        lock_engine();
        aarch64_shadow_leave_locked(arch_state);
        unlock_engine();
    }
    GuestContext regs;
    aarch64_shadow_save_context(&regs, arch_state, next_pc);
    GuestSyscall call = {
        .number = regs.x[8],
        .args = {regs.x[0], regs.x[1], regs.x[2], regs.x[3], regs.x[4], regs.x[5]},
        .regs = &regs,
    };
    __atomic_add_fetch(&arm.syscalls, 1, __ATOMIC_RELAXED);
    windows_guest_syscall(thread->owner, &call, next_pc - 4);
    uint64_t pc = aarch64_shadow_load_context(arch_state, &regs);
    uintptr_t shadow;
    if (parked_fast) {
        shadow = aarch64_shadow_unpark_fast(arm.space.shadow, arch_state, pc);
        if (shadow) return shadow;
        lock_engine();
        aarch64_shadow_leave_locked(arch_state);
        shadow = aarch64_shadow_enter_locked(arm.space.shadow, arch_state, pc);
        unlock_engine();
    } else {
        lock_engine();
        shadow = aarch64_shadow_enter_locked(arm.space.shadow, arch_state, pc);
        unlock_engine();
    }
    if (!shadow) fatal_stop(pc, pc, 139, "invalid continuation PC");
    return shadow;
}

// ---- The engine of the Windows worker (host/win32/guest.h) -------------------------------------

// WindowsGuestEngine.configure: the CPU the guest is shown. A named baseline is also its instruction
// set, which the translator holds it to (arch/aarch64/insn_isa.h).
static const char *configure(const char *insn_policy, const char *cpu, GuestCpuModel *out) {
    if (insn_policy) return "--insn-policy sets the x86-64 engine's policy";
    int baseline = cpu ? guest_cpu_baseline_parse(GUEST_AARCH64, cpu) : (int)guest_cpu_default_baseline(GUEST_AARCH64);
    if (baseline < 0) return "unknown CPU baseline";
    const char *failure = guest_isa_choose(&aarch64_isa_translator, (GuestCpuBaseline)baseline, &arm.cpu, &arm.isa, NULL);
    if (!failure) *out = arm.cpu;
    return failure;
}

// A fork child's settings: the CPU and the instruction set its parent chose.
typedef struct {
    GuestCpuModel cpu;
    GuestIsaPolicy isa;
} Settings;

static void save_settings(void *out) {
    const Settings settings = {.cpu = arm.cpu, .isa = arm.isa};
    memcpy(out, &settings, sizeof(settings));
}

static void load_settings(const void *in) {
    Settings settings;
    memcpy(&settings, in, sizeof(settings));
    arm.cpu = settings.cpu;
    arm.isa = settings.isa;
}

static const GuestIsaPolicy *engine_isa(void) { return &arm.isa; }

static void set_cpu(const GuestCpuModel *cpu, const GuestIsaPolicy *isa) {
    arm.cpu = *cpu;
    arm.isa = *isa;
}

static WindowsEngineSpace *space_open(KernelProcess *process, WindowsInstance *instance, WindowsGuestShare share,
                                      const char **why) {
    (void)instance, (void)share, (void)why; // the engine shares no translations on Windows yet
    if (arm.space.process) return NULL; // one guest process (no space_fork)
    // A guest window's (window_memory.h): its code, its threads' x27 and SP, its faults.
    shadow_host.memory = process->memory;
    shadow_host.window = process->memory->window;
    AArch64ShadowSpace *shadow = aarch64_shadow_init(&shadow_host);
    if (!shadow) return NULL;
    arm.space = (WindowsEngineSpace){.shadow = shadow, .process = process};
    exec_hooks_set(process->memory, &aarch64_shadow_exec_hooks, shadow);
    return &arm.space;
}

static void space_close(WindowsEngineSpace *space) {
    exec_hooks_set(space->process->memory, NULL, NULL);
    lock_engine_state();
    aarch64_shadow_close(space->shadow);
    unlock_engine_state();
}

// WindowsGuestEngine.start: the handler of write watches and of a guest window's faults.
// With --debug gdb=PORT, the debugger's server (engine/shadow/gdb_rsp.h), which the first program
// waits for (enter_guest); a fork child's has none (gdb_rsp_fork_child).
static const char *start(WindowsEngineSpace *first) {
    int gdb_port = gdb_rsp_port();
    if (gdb_port < 0) return "--debug gdb=PORT: not a port";
    if (gdb_port > 0 && aarch64_shadow_gdb_init(first->shadow, gdb_port, 2) != 0)
        return "cannot start the GDB/LLDB server (--debug gdb)";
    arm.gdb_first_stop = gdb_port > 0;
    return AddVectoredExceptionHandler(1, win_veh_handler) ? NULL : "cannot register the write-watch handler";
}

static void space_exec(WindowsEngineSpace *space) {
    lock_engine_state(); // under the process's ALL locks: execve
    aarch64_shadow_reset(space->shadow);
    unlock_engine_state();
}

static void memory_change(WindowsEngineSpace *space, uint64_t address, uint64_t size) {
    lock_engine();
    aarch64_shadow_invalidate(space->shadow, address, (size_t)size);
    unlock_engine();
}

static void print_stats(WindowsEngineSpace *space) {
    char line[1024];
    aarch64_shadow_format_stats(space->shadow, line, sizeof(line));
    fprintf(stderr, "vmia stats: syscalls=%llu %s\n", (unsigned long long)arm.syscalls, line);
}

static WindowsEngineThread *thread_new(WindowsThread *owner) {
    WindowsEngineThread *thread = _aligned_malloc(sizeof(*thread), 64);
    if (!thread) return NULL;
    memset(thread, 0, sizeof(*thread));
    thread->owner = owner;
    return thread;
}

static void thread_free(WindowsEngineThread *thread) { _aligned_free(thread); }

// The thread runs in `space` from now on, with the low window's bias when there is one.
static void attach(WindowsEngineSpace *space, WindowsEngineThread *thread) {
    thread->arch.fixed_bias = arm.fixed_bias;
    lock_engine_state();
    aarch64_shadow_thread_attach(space->shadow, &thread->arch);
    unlock_engine_state();
}

// The registers a program starts with: all zero but sp, at `entry`, which the thread runs next.
static void thread_entry(WindowsEngineSpace *space, WindowsEngineThread *thread, GuestAddress entry, GuestAddress sp) {
    attach(space, thread);
    memset(&thread->arch.saved_v, 0, sizeof(thread->arch.saved_v));
    thread->start_pc = aarch64_shadow_load_context(&thread->arch, &(GuestContext){.sp = sp.value, .pc = entry.value});
    thread->arch.tls = 0;
}

static void thread_context(WindowsEngineThread *thread, GuestContext *regs) {
    aarch64_shadow_save_context(regs, &thread->arch, thread->start_pc);
}

static void first_safe_point(WindowsEngineThread *thread) { thread->first_stop = 1; }

// The child starts with the parent's registers at the call, x0 0.
static int thread_clone(WindowsEngineSpace *space, WindowsEngineThread *child, WindowsEngineThread *parent,
                        const GuestContext *regs, uint64_t stack) {
    attach(space, child);
    child->start_pc = aarch64_shadow_load_context(&child->arch, regs);
    child->arch.saved_x[0] = 0;
    if (stack) aarch64_set_guest_sp(&child->arch, stack); // attached: a window's host address
    child->arch.tls = parent->arch.tls;
    return 0;
}

static int thread_restore(WindowsEngineSpace *space, WindowsEngineThread *thread,
                          const KernelSnapshotRestoredThread *record) {
    uint64_t tls = thread->arch.tls;
    attach(space, thread);
    return aarch64_shadow_thread_restore(&thread->arch, record->regs, record->regs_size, tls, &thread->start_pc) ? -1
                                                                                                             : 0;
}

static uint64_t thread_tls(const WindowsEngineThread *thread) { return thread->arch.tls; }
static void set_thread_tls(WindowsEngineThread *thread, uint64_t tls) { thread->arch.tls = tls; }

static void thread_snapshot(const WindowsEngineThread *thread, KernelSnapshotThread *out) { out->tls = thread->arch.tls; }

// WindowsGuestEngine.run: from the thread's start_pc, with the dispatch stack on this frame, which
// never returns.
__attribute__((noreturn)) static void run(WindowsEngineThread *thread) {
    _Alignas(16) unsigned char dispatch_stack[WIN_DISPATCH_STACK_SIZE];
    thread->arch.dispatch_sp = dispatch_stack + sizeof(dispatch_stack);
    if (thread->first_stop) {
        thread->first_stop = 0;
        _Alignas(16) unsigned char vector[32][16];
        GuestContext regs = {.v = vector};
        aarch64_shadow_save_context(&regs, &thread->arch, thread->start_pc);
        windows_guest_safe_point(thread->owner, &regs, NULL);
        thread->start_pc = aarch64_shadow_load_context(&thread->arch, &regs);
    }
    enter_guest(thread, thread->start_pc);
}

static void thread_exit(WindowsEngineThread *thread) {
    lock_engine_state();
    aarch64_shadow_thread_exit(&thread->arch);
    unlock_engine_state();
    _aligned_free(thread);
}

// A fork child's thread (ForkThread's engine record): its registers, its vector registers and its
// thread pointer. Not of a program in the low window, which the child, whose memory is the
// parent's at the same addresses, does not open (place_fixed).
typedef struct {
    GuestContext regs; // its v points nowhere: they follow
    _Alignas(16) unsigned char v[32][16];
    uint64_t tls;
} ForkRegisters;

static int fork_thread_save(const WindowsEngineThread *parent, const GuestContext *regs, uint64_t stack, uint64_t tls,
                            void *out) {
    (void)parent;
    if (arm.redirect_low_window) return -LINUX_ENOSYS;
    ForkRegisters record = {.regs = *regs, .tls = tls};
    guest_abi_aarch64.syscall_return(&record.regs, 0);
    if (stack) guest_abi_aarch64.set_stack_pointer(&record.regs, stack);
    if (regs->v) memcpy(record.v, regs->v, sizeof(record.v));
    record.regs.v = NULL;
    memcpy(out, &record, sizeof(record));
    return 0;
}

static int fork_thread_load(WindowsEngineSpace *space, WindowsEngineThread *thread, const void *in) {
    ForkRegisters record;
    memcpy(&record, in, sizeof(record));
    GuestContext regs = record.regs;
    regs.v = record.v;
    attach(space, thread);
    thread->start_pc = aarch64_shadow_load_context(&thread->arch, &regs);
    thread->arch.tls = record.tls;
    return 0;
}

const WindowsGuestEngine windows_guest_engine_aarch64 = {
    .name = "AArch64", .machine = GUEST_AARCH64, .abi = &guest_abi_aarch64,
    .syscall = linux_aarch64_syscall, .vdso_trap = 0xd4000001u, // svc #0
    .place_fixed = place_fixed, .prepare_vdso = calibrate_vdso, .vdso_sigreturn = vdso_sigreturn,
    .configure = configure, .settings_bytes = sizeof(Settings), .save_settings = save_settings,
    .load_settings = load_settings, .translator = &aarch64_isa_translator, .isa = engine_isa, .set_cpu = set_cpu,
    .space_open = space_open, .space_close = space_close, .start = start, .space_exec = space_exec,
    .memory_change = memory_change, .print_stats = print_stats,
    .thread_new = thread_new, .thread_free = thread_free, .thread_entry = thread_entry, .thread_clone = thread_clone,
    .thread_context = thread_context,
    .thread_restore = thread_restore, .tls = thread_tls, .set_tls = set_thread_tls,
    .thread_snapshot = thread_snapshot, .run = run, .thread_exit = thread_exit, .kick = kick_thread,
    .first_safe_point = first_safe_point,
    .fork_thread_bytes = sizeof(ForkRegisters), .fork_thread_save = fork_thread_save,
    .fork_thread_load = fork_thread_load,
};

// The debugging switches (core/util/debug_options.h): the engine's, the host's, the guest window's
// (core/instance/window_setting.h) and this worker's.
static const DebugOptionInfo worker_debug_options[] = {
    {"shadow-stats", NULL, "print the engine's counters when a process ends"},
    {"shadow-trace", NULL, "report every system call"},
    {NULL, NULL, NULL},
};
const DebugOptionInfo *const instance_debug_options[] = {aarch64_shadow_debug_options, gdb_rsp_debug_options,
                                                         windows_memory_debug_options, window_debug_options,
                                                         worker_debug_options, NULL};
static const char *const sandboxes[] = {"appcontainer", "none", NULL};
const RunHost instance_host = {
    .platform = "linux/arm64", .sandboxes = sandboxes, .empty_root = true, .pack_root = true, .detach = true,
    .serial = true, .names = true, .exec = true, .snapshot = true, .publish = true, .gui = true, .gui_screen = true, .gpu = true, .audio = true,
};

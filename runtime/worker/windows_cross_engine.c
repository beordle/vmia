// The Windows worker's engine of the ARM architectures' programs through the IR's JIT (cross_elf.h,
// host/win32/guest.h): AArch64 and the 32-bit ARM an AArch64 process runs beside it. An x64 host
// runs all of them here; an ARM64 one, whose own engine is AArch64's, what an execve of an ARM
// program leaves the process with (guest.c, change_engine).
// refactor/58-arm32.md, section 9.
//
// Every guest process is in a guest window of its own (host/win32/window_memory.h): Windows keeps
// memory of the host process's below 4 GiB, where a 32-bit program's is all of it, and the JIT finds
// guest memory through GuestMemory whatever the window. So a fork is always one in this host process
// (core/task/inprocess.h), and an execve builds the program in a window of its own ABI's.

#include "abi/cpu_model.h"
#if defined(__aarch64__) || defined(_M_ARM64)
#include "arch/ir/emit_aarch64.h"
#define HOST_EMIT ir_a64_emit_jit
#else
#include "arch/ir/emit_x86_64.h"
#define HOST_EMIT ir_x64_emit_jit
#endif
#include "arch/ir/ir_jit_share.h"
#include "core/linux_errno.h"
#include "core/mm/mm.h"
#include "core/task/exec_hooks.h"
#include "core/task/sys_signal.h"
#include "core/util/debug_options.h"
#include "host/win32/guest.h"
#include "host/win32/memory.h"
#include "worker/cross_elf.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    SHARED_META_BYTES = 32u * 1024u * 1024u,
    SHARED_CODE_BYTES = 32u * 1024u * 1024u,
    THREAD_CODE_BYTES = 2u * 1024u * 1024u,
};

struct WindowsEngineSpace {
    KernelProcess *process;
    _Atomic uint64_t generation; // of its mappings, which the JIT checks its blocks by
};

struct WindowsEngineThread {
    WindowsThread *owner;
    CrossThread *core; // once the thread has registers
    void *code;        // its JIT's
    _Atomic int interrupted; // a kick asks for a safe point
};

static struct {
    GuestCpuModel cpu;
    IrJitShare share; // the host process's translations, of all its guest processes
    int shared;
    _Atomic uint64_t syscalls;
} cross;

// ---- Address spaces -------------------------------------------------------------------------------

static void invalidate(void *backend, uint64_t start, size_t size) {
    (void)start, (void)size;
    atomic_fetch_add_explicit(&((WindowsEngineSpace *)backend)->generation, 1, memory_order_release);
}

static void nothing(void *backend) { (void)backend; }

static const ExecHooks exec_hooks = {.invalidate = invalidate, .host_block = nothing, .host_unblock = nothing};

static WindowsEngineSpace *space_open(KernelProcess *process, WindowsInstance *instance, WindowsGuestShare share,
                                      const char **why) {
    (void)instance, (void)share, (void)why; // host processes share no translations
    WindowsEngineSpace *space = calloc(1, sizeof(*space));
    if (!space) return NULL;
    space->process = process;
    atomic_init(&space->generation, 1);
    exec_hooks_set(process->memory, &exec_hooks, space);
    return space;
}

static void space_close(WindowsEngineSpace *space) {
    exec_hooks_set(space->process->memory, NULL, NULL);
    free(space);
}

static void space_exec(WindowsEngineSpace *space) { invalidate(space, 0, 0); }

static void space_fork(WindowsEngineSpace *child, WindowsEngineSpace *parent) { (void)child, (void)parent; }

static void print_stats(WindowsEngineSpace *space) {
    (void)space;
    uint64_t published = 0, hits = 0;
    size_t meta = 0, code = 0;
    if (cross.shared) ir_jit_share_stats(&cross.share, &published, &hits, &meta, &code);
    fprintf(stderr, "vmia stats: syscalls=%llu shared blocks=%llu hits=%llu code=%zu\n",
            (unsigned long long)atomic_load(&cross.syscalls), (unsigned long long)published, (unsigned long long)hits,
            code);
}

// An access of a page of a mapping of a tmpfs file that its section only reserves, by the JIT or by
// core: core holds the page, and the access goes again (windows_memory_touch). Every other fault is
// the worker's own: the JIT checks the guest's permissions before it touches guest memory.
static LONG WINAPI touch_page(EXCEPTION_POINTERS *pointers) {
    const EXCEPTION_RECORD *record = pointers->ExceptionRecord;
    if (record->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || record->NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;
    uintptr_t address = (uintptr_t)record->ExceptionInformation[1];
    WindowsThread *thread = windows_guest_active();
    KernelProcess *process = thread ? thread->guest.task.process : NULL;
    if (!process || !process->memory || !windows_view_reserved(address)) return EXCEPTION_CONTINUE_SEARCH;
    int take = !(thread->guest.task.locks_held & KERNEL_HELD_MEMORY);
    if (take) kernel_rwlock_read_lock(&process->locks.mm);
    int touched = windows_memory_touch(process->instance, process->memory, address,
                                       record->ExceptionInformation[0] == 1 ? GUEST_WRITE : GUEST_READ);
    if (take) kernel_rwlock_read_unlock(&process->locks.mm);
    return touched > 0 ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}

static void *new_code(size_t size) {
    return VirtualAlloc(NULL, size, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
}

// Code the JIT wrote, before it runs: an ARM64 processor's instruction cache may hold what was there
// (on x64 this does nothing).
static void code_written(void *code, size_t used, void *context) {
    (void)context;
    if (used) FlushInstructionCache(GetCurrentProcess(), code, used);
}

static const char *start(WindowsEngineSpace *first) {
    (void)first;
    static const IrJitShareExecOps ops = {.end_write = code_written};
    void *meta = VirtualAlloc(NULL, SHARED_META_BYTES, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    void *code = new_code(SHARED_CODE_BYTES);
    cross.shared = meta && code &&
                   !ir_jit_share_init(&cross.share, meta, SHARED_META_BYTES, code, SHARED_CODE_BYTES, &ops);
    if (!cross.shared) { // each thread translates for itself
        if (meta) VirtualFree(meta, 0, MEM_RELEASE);
        if (code) VirtualFree(code, 0, MEM_RELEASE);
    }
    return AddVectoredExceptionHandler(1, touch_page) ? NULL : "cannot register the engine's fault handler";
}

// ---- Threads --------------------------------------------------------------------------------------

static WindowsEngineThread *thread_new(WindowsThread *owner) {
    WindowsEngineThread *thread = calloc(1, sizeof(*thread));
    if (thread) thread->owner = owner;
    return thread;
}

static void thread_free(WindowsEngineThread *thread) {
    cross_thread_free(thread->core);
    if (thread->code) VirtualFree(thread->code, 0, MEM_RELEASE);
    free(thread);
}

// The thread's CPU and JIT in `space`: a copy of `parent`'s, which its clone or fork returned 0 in
// (`regs`, on `stack` when not 0), or a new one. 0 or a negative errno.
static int make_core(WindowsEngineSpace *space, WindowsEngineThread *thread, const WindowsEngineThread *parent,
                     const GuestContext *regs, uint64_t stack, uint64_t tls) {
    static const IrJitExecOps ops = {.end_write = code_written};
    if (!(thread->code = new_code(THREAD_CODE_BYTES))) return -LINUX_ENOMEM;
    GuestMemory *memory = space->process->memory;
    thread->core = parent ? cross_thread_clone(parent->core, regs, memory, &space->generation, &cross.cpu, &ops,
                                               HOST_EMIT, thread->code, THREAD_CODE_BYTES, stack, tls)
                          : cross_thread_new(&cross_guest_aarch64, memory, &space->generation, &cross.cpu, &ops,
                                             HOST_EMIT, thread->code, THREAD_CODE_BYTES);
    if (!thread->core) return -LINUX_ENOMEM; // thread_free has the rest
    if (cross.shared) cross_thread_attach_share(thread->core, &cross.share);
    return 0;
}

static void thread_entry(WindowsEngineSpace *space, WindowsEngineThread *thread, GuestAddress entry, GuestAddress sp) {
    const CrossGuest *guest = cross_guest(space->process->abi->machine);
    if ((!thread->core && make_core(space, thread, NULL, NULL, 0, 0)) ||
        cross_thread_start(thread->core, guest, entry.value, sp.value, 0, NULL)) {
        fputs("vmia: no memory for the program's first thread\n", stderr);
        windows_guest_crash(125);
    }
}

static int thread_clone(WindowsEngineSpace *space, WindowsEngineThread *child, WindowsEngineThread *parent,
                        const GuestContext *regs, uint64_t stack) {
    return make_core(space, child, parent, regs, stack, cross_thread_get_tls(parent->core));
}

static int thread_fork(WindowsEngineSpace *space, WindowsEngineThread *child, WindowsEngineThread *parent,
                       uint64_t stack, uint64_t tls) {
    return make_core(space, child, parent, parent->owner->guest.task.regs, stack, tls);
}

static void thread_context(WindowsEngineThread *thread, GuestContext *regs) {
    cross_thread_save_regs(thread->core, regs, 0);
}

static void thread_resume(WindowsEngineThread *thread, const GuestContext *regs) {
    cross_thread_load_regs(thread->core, regs, cross_thread_get_tls(thread->core));
}

static uint64_t thread_tls(const WindowsEngineThread *thread) { return cross_thread_get_tls(thread->core); }
static void set_thread_tls(WindowsEngineThread *thread, uint64_t tls) { cross_thread_set_tls(thread->core, tls); }

static void thread_bases(WindowsEngineThread *thread, int set, uint64_t bases[2]) {
    if (set) set_thread_tls(thread, bases[0]);
    else bases[0] = thread_tls(thread), bases[1] = 0;
}

// CrossRunHost, of a WindowsEngineThread.
static int kicked(void *context) {
    WindowsEngineThread *thread = context;
    return atomic_load_explicit(&thread->interrupted, memory_order_relaxed) &&
           atomic_exchange(&thread->interrupted, 0);
}

static void safe_point(void *context, GuestContext *regs, const KernelGuestFault *fault) {
    windows_guest_safe_point(((WindowsEngineThread *)context)->owner, regs, fault);
}

static void handle_syscall(void *context, GuestSyscall *call) {
    WindowsThread *owner = ((WindowsEngineThread *)context)->owner;
    atomic_fetch_add_explicit(&cross.syscalls, 1, memory_order_relaxed);
    windows_guest_syscall(owner, call, owner->guest.task.process->abi->program_counter(call->regs) - 4);
}

__attribute__((noreturn)) static void failed(void *context) {
    (void)context;
    windows_guest_crash(125);
}

__attribute__((noreturn)) static void run(WindowsEngineThread *thread) {
    static const CrossRunHost host = {
        .interrupted = kicked, .safe_point = safe_point, .syscall = handle_syscall, .failed = failed};
    cross_thread_run(thread->core, &thread->owner->guest.task, &host, thread);
}

static void kick(WindowsThread *thread) { atomic_store(&thread->engine->interrupted, 1); }

// ---- What the worker asks of the engine ------------------------------------------------------------

static GuestSyscallResult syscall_of(KernelTask *task, const GuestSyscall *call) {
    return task->process->abi->machine == GUEST_ARM ? linux_arm_syscall(task, call) : linux_aarch64_syscall(task, call);
}

static const GuestAbi *program_abi(GuestMachine machine) { return cross_guest(machine)->abi; }

static const char *configure(const char *insn_policy, const char *cpu, GuestCpuModel *out) {
    static char error[128];
    if (insn_policy) return "--insn-policy sets the x86-64 engine's policy";
    const char *why = cross_cpu_model(cpu, &cross.cpu, error, sizeof(error));
    if (!why) *out = cross.cpu;
    return why;
}

static void save_settings(void *out) { memcpy(out, &cross.cpu, sizeof(cross.cpu)); }
static void load_settings(const void *in) { memcpy(&cross.cpu, in, sizeof(cross.cpu)); }

static const char *window_check(const GuestWindow *window) {
    return guest_window_chunked(window) ? "this engine's programs run in a linear guest window" : NULL;
}

const WindowsGuestEngine windows_guest_engine_cross = {
    .name = "AArch64", .machine = GUEST_AARCH64, .compat32 = GUEST_ARM, .abi = &guest_abi_aarch64,
    .program_abi = program_abi,
    .window = {.kind = WINDOW_SETTING_LINEAR, .bytes = (uint64_t)WINDOW_SETTING_DEFAULT_GIB << 30},
    .syscall = syscall_of, .vdso_trap = 0xd4000001u, // svc #0
    .configure = configure, .settings_bytes = sizeof(GuestCpuModel), .save_settings = save_settings,
    .load_settings = load_settings, .window_check = window_check,
    .space_open = space_open, .space_close = space_close, .start = start, .space_exec = space_exec,
    .space_fork = space_fork, .print_stats = print_stats,
    .thread_new = thread_new, .thread_free = thread_free, .thread_entry = thread_entry, .thread_clone = thread_clone,
    .thread_fork = thread_fork, .thread_context = thread_context,
    .thread_resume = thread_resume, .tls = thread_tls, .set_tls = set_thread_tls,
    .thread_bases = thread_bases, .run = run, .thread_exit = thread_free, .kick = kick,
};

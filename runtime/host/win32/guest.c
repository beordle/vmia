#include "guest.h"
#include "worker.h"
#include "memory.h"
#include "window_memory.h"
#include "broker.h"
#include "fd_events.h"
#include "children.h"
#include "snapshot.h"
#include "fork.h"
#include "host_file.h"
#include "image.h"
#include "instance.h"
#include "mounts.h"
#include "signals.h"
#include "socket_handoff.h"
#include "threads.h"
#include "win_hal.h"
#include "usage.h"
#include "../../core/instance/launch.h"
#include "../../core/abi_wire.h"
#include "core/task/image.h"
#include "core/task/guest_thread.h"
#include "core/task/inprocess.h"
#include "core/task/clock.h"
#include "core/task/cred.h"
#include "core/task/sys_cred.h"
#include "core/event/epoll.h"
#include "core/task/exec_record.h"
#include "host/win32/errno_map.h"
#include "core/task/exec_hooks.h"
#include "core/fd/file_io.h"
#include "core/event/futex.h"
#include "core/audio/dsp.h"
#include "core/gpu/virtgpu.h"
#include "core/instance/instance.h"
#include "host/win32/audio_winmm.h"
#include "display/gui_win32.h"
#include "host/win32/gles_wgl.h"
#include "core/mm/mm.h"
#include "core/task/program.h"
#include "core/task/signal.h"
#include "core/fd/sys_file.h"
#include "core/task/sys_process.h"
#include "core/task/sys_task.h"
#include "core/task/seccomp.h"
#include "core/task/sys_signal.h"
#include "core/task/signalfd.h"
#include "core/task/vdso.h"
#include "core/tty/pty.h"
#include "core/task/execve.h"
#include "../../engine/shadow/gdb_rsp.h"
#include "core/task/vfork.h"
#include "../../core/fs/builtin.h"
#include "core/net/loopback.h"
#include "core/net/socket.h"
#include "../../core/net/unix_socket.h"

#include <process.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    GUEST_STACK_BYTES = MM_STACK_BYTES, // in the arena, where core/mm/mm.h's layout puts it
    // The fork records' room for the engine's (ForkProcess.settings, ForkThread.engine): what it says
    // it needs is checked as the worker starts.
    ENGINE_SETTINGS_BYTES = 2048,
    ENGINE_FORK_THREAD_BYTES = 8192,
};

// The engines this build has: those the host's processor runs translated code of
// (refactor/05-engine.md, section 5.3). The guest's machine picks one (choose_engine): its first
// program's ELF header, a snapshot's header, or a fork record's.
static const WindowsGuestEngine *const engines[] = {
#if defined(__x86_64__) || defined(_M_X64)
    &windows_guest_engine_x86_64,
    &windows_guest_engine_cross,
#endif
#if defined(__aarch64__) || defined(_M_ARM64)
    &windows_guest_engine_aarch64,
    &windows_guest_engine_cross,
#endif
};

// The worker's engine, the guest machine's (choose_engine), before anything else reads it.
static const WindowsGuestEngine *engine;

// Held shared by a kick, which looks at a thread's engine, and alone by change_engine, which
// replaces it. An engine's own lock is under it.
static SRWLOCK engine_kicks = SRWLOCK_INIT;

static _Thread_local WindowsThread *active;

// One guest process the worker runs, and what is its own: its kernel process, its memory (in a guest
// window of its own when it has one) and the engine of it, its descriptors and file state, its program,
// its futexes, its threads. Everything else of the worker (`worker`, below) is the host process's or
// the instance's, which all of its guest processes share. A worker runs one guest process, its root,
// unless guest windows let fork and a vfork child's execve make others beside it, in this host process
// (`worker.multi`, refactor/22-single-process.md, section 15). Code that runs for a task finds it from
// the task's process (worker_process).
typedef struct WorkerProcess {
    KernelProcess process; // its memory is image.memory
    WindowsImage image;
    WindowsWindow *window; // the guest window image.memory is in, when there is one
    WindowsEngineSpace *engine; // the engine of image.memory
    GuestFdTable files;
    KernelFiles kernel_files; // the mount table, working directory and umask over `files`
    KernelProgram program; // the program that runs now: /proc/self shows the root's
    KernelFutexTable futex;
    KernelFutexWords futex_words; // PI futexes and robust lists: core/'s, waiting in `futex`
    // Its sockets, over its descriptors and file state (KernelProcess.files, .sockets); a vfork
    // child has its own copies (core/task/vfork.h).
    GuestSockets sockets;
    WindowsThread main_thread;
    int exit_code; // as its last thread's exit gave it, for a process that ends alone
} WorkerProcess;

// The guest process whose memory `process` runs in: its own, or a vfork child's parent's, which the
// child shares (core/task/vfork.h).
static WorkerProcess *worker_process(const KernelProcess *process) {
    return (WorkerProcess *)((char *)process->memory - offsetof(WorkerProcess, image.memory));
}

static struct {
    WorkerProcess *root; // the guest process this host process was started for
    WindowsInstance instance; // the process's instance (host/win32/instance.h)
    WindowsMounts mounts; // what the guest's file systems are made of; a fork child inherits it
    int trace;
    // Whether the root shares translations with the instance's other processes.
    WindowsGuestShare share;
    GuestCpuModel cpu; // what the guest is shown of its CPU (engine->configure)
    char cpu_features[1024]; // /proc/cpuinfo's Features, of `cpu`
    // --debug window (start_window; core/instance/window_setting.h): the setting every guest window
    // of the worker is opened with, which its fork children read from the switches they inherit.
    WindowSetting window;
    // With a guest window, a fork or a vfork child's execve makes a guest process in this host
    // process (`multi`), each in a window of its own, all of them in `inprocess.set`; --debug
    // window-fork=host (`fork_host`) keeps the host's fork, for comparison.
    int fork_host, multi;
    int started; // the host process's first engine started (engine->start)
    KernelInprocess inprocess_storage;
    KernelInprocess *inprocess; // &inprocess_storage with `multi`, else NULL
    Win32Gui *gui;
} worker;

WindowsThread *windows_guest_active(void) { return active; }
WindowsEngineSpace *windows_guest_space(const KernelProcess *process) { return worker_process(process)->engine; }
int windows_guest_tracing(void) { return worker.trace; }

// The switches this process was started with, as its children take them (ForkProcess.debug):
// each ended by a NUL.
enum { DEBUG_BYTES = 512, DEBUG_SETTINGS = 32 };
static char debug_text[DEBUG_BYTES];
static uint32_t debug_count;

// Sets the `count` switches in `text`, each ended by a NUL, which the launcher has checked. 0, or
// -1 when they are not what they claim to be.
static int set_debug_options(const char *text, size_t size, uint32_t count) {
    static const char *settings[DEBUG_SETTINGS];
    if (size > DEBUG_BYTES || count > DEBUG_SETTINGS) return -1;
    memcpy(debug_text, text, size);
    size_t used = 0;
    for (uint32_t index = 0; index < count; ++index) {
        const char *end = used < size ? memchr(debug_text + used, 0, size - used) : NULL;
        if (!end) return -1;
        settings[index] = debug_text + used;
        used = (size_t)(end - debug_text) + 1;
    }
    debug_count = count;
    if (debug_options_set(settings, count, instance_debug_options)) return -1;
    worker.trace = debug_option("shadow-trace") != NULL;
    return 0;
}

static int reject(const char *message) {
    fprintf(stderr, "vmia: %s\n", message);
    return 125;
}

// The worker dies of a fault that is no guest signal: its threads' robust lists are walked first,
// as Linux's exit would (core/task/sys_process.h), since nobody walks them once it is gone.
_Noreturn void windows_guest_crash(unsigned code) {
    kernel_process_robust_exit(&worker.root->process);
    ExitProcess(code);
}

static _Noreturn void crash(UINT code) { windows_guest_crash(code); }

// A host exception that no handler took: the worker crashes, and walks its robust lists. It says
// first what the exception was and where, as an offset into the module it was in (the worker's own
// image, whose symbols the build has), on its standard error: a crash in a run nobody watches (CI)
// leaves no dump, and the exit status alone (0xC0000005) does not say where.
static LONG WINAPI unhandled_exception(EXCEPTION_POINTERS *exception) {
    const EXCEPTION_RECORD *record = exception->ExceptionRecord;
    uintptr_t at = (uintptr_t)record->ExceptionAddress;
    HMODULE module = NULL;
    wchar_t path[MAX_PATH] = L"?";
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCWSTR)at, &module))
        GetModuleFileNameW(module, path, MAX_PATH);
    const wchar_t *name = wcsrchr(path, L'\\');
    name = name ? name + 1 : path;
    char line[512];
    int length = snprintf(line, sizeof(line), "vmia: unhandled exception 0x%08lx at %ls+0x%llx (0x%llx)",
                          (unsigned long)record->ExceptionCode, name,
                          (unsigned long long)(at - (uintptr_t)module), (unsigned long long)at);
    if (record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && record->NumberParameters >= 2 && length > 0 &&
        (size_t)length < sizeof(line))
        length += snprintf(line + length, sizeof(line) - (size_t)length, ", %s 0x%llx",
                           record->ExceptionInformation[0] == 0 ? "reading"
                           : record->ExceptionInformation[0] == 8 ? "executing" : "writing",
                           (unsigned long long)record->ExceptionInformation[1]);
    if (length > 0 && (size_t)length < sizeof(line) - 1) {
        line[length++] = '\n';
        DWORD written;
        WriteFile(GetStdHandle(STD_ERROR_HANDLE), line, (DWORD)length, &written, NULL);
    }
    kernel_process_robust_exit(&worker.root->process);
    return EXCEPTION_CONTINUE_SEARCH;
}

// How this worker loads programs (host/win32/image.h): the engine's machine, and the instance's
// images, which its processes share.
static WindowsLoader loader;

// The worker's start: what it knows of its engine. 0, or the worker's failure.
static int start_worker(void) {
    for (size_t index = 0; index < sizeof(engines) / sizeof(engines[0]); ++index)
        if (engines[index]->settings_bytes > ENGINE_SETTINGS_BYTES ||
            engines[index]->fork_thread_bytes > ENGINE_FORK_THREAD_BYTES)
            return reject("the engine's fork records do not fit the worker's");
    return 0;
}

// What a process and its first thread have of the engine.
static int equip_process(WorkerProcess *self);

// Whether `candidate` runs programs of `machine`.
static int engine_runs(const WindowsGuestEngine *candidate, GuestMachine machine) {
    return machine != GUEST_ANY && (candidate->machine == machine || candidate->compat32 == machine);
}

// The engine a program of `machine` runs in: the worker's when it does, else the first that does,
// or NULL where this build has none: the host's processor cannot run it.
static const WindowsGuestEngine *engine_for(GuestMachine machine) {
    if (engine && engine_runs(engine, machine)) return engine;
    for (size_t index = 0; index < sizeof(engines) / sizeof(engines[0]); ++index)
        if (engine_runs(engines[index], machine)) return engines[index];
    return NULL;
}

// The 32-bit ABI a process of `machine` runs programs of too, in its own engine or in one its
// execve changes to (KernelProcess.compat).
static GuestMachine compat32_of(GuestMachine machine) {
    for (size_t index = 0; index < sizeof(engines) / sizeof(engines[0]); ++index)
        if (engines[index]->machine == machine && engines[index]->compat32) return engines[index]->compat32;
    return GUEST_ANY;
}

// How `next` loads programs, for a guest shown `cpu`.
static WindowsLoader loader_of(const WindowsGuestEngine *next, const GuestCpuModel *cpu) {
    return (WindowsLoader){
        .cpu = cpu, .vdso_trap = next->vdso_trap,
        .place_fixed = next->place_fixed, .prepare_vdso = next->prepare_vdso,
        .instance = &worker.instance.local.instance,
    };
}

// The worker runs `next` from here on.
static void use_engine(const WindowsGuestEngine *next) {
    engine = next;
    loader = loader_of(next, &worker.cpu);
}

// The engine of guest `machine`, which this worker runs from here on, its root `self` first.
// -LINUX_ENOEXEC where this build has none.
static int choose_engine(WorkerProcess *self, GuestMachine machine) {
    const WindowsGuestEngine *found = engine_for(machine);
    if (!found) return -LINUX_ENOEXEC;
    use_engine(found);
    return equip_process(self);
}

// The machine of the guest a worker starts without a snapshot: its first program's, which a
// process's files and /proc are of (as Linux's personality, which execve sets): *machine, which may be
// the 32-bit ABI the engine's processes run beside their own.
static int choose_program_engine(WorkerProcess *self, const KernelProgram *program, GuestMachine *machine) {
    if (elf_machine(program->exec.contents.data, program->exec.contents.size, machine) || choose_engine(self, *machine))
        return -LINUX_ENOEXEC;
    kernel_files_set_machine(&self->kernel_files, engine->machine);
    kernel_builtin_set_machine(&worker.mounts.table.vfs, engine->machine);
    return 0;
}

// The ABI of a program of `machine` in `in`, and in the worker's engine.
static const GuestAbi *program_abi_in(const WindowsGuestEngine *in, GuestMachine machine) {
    return in->program_abi ? in->program_abi(machine) : in->abi;
}
static const GuestAbi *program_abi(GuestMachine machine) { return program_abi_in(engine, machine); }

// Whether [address, address + size) of `memory` is mapped with `permissions`.
static int mapped(const GuestMemory *memory, uint64_t address, size_t size, unsigned permissions) {
    return guest_memory_prefix(memory, (GuestAddress){address}, size, permissions) == size;
}

static KernelHandoffFiles socket_handoff(const WindowsSnapshotView *view);

// A vfork child (core/task/vfork.h, start_vfork) runs on the thread that called vfork, as a process of
// its own, with a descriptor table and file state of its own; the WorkerProcess's own (process,
// files, kernel_files) stay the parent's, whose other threads go on meanwhile.
typedef struct {
    KernelVforkChild child; // first: what core/task/vfork.h hands back is this
    uint64_t tls, clear_tid; // the parent thread's own, which it gets back (finish_vfork)
} WindowsVfork;

// The descriptors of the process `task` runs for (KernelProcess.files: a vfork child's own).
static GuestFdTable *files_of(const KernelTask *task) { return kernel_task_files(task)->table; }

// What a guest process of the worker is to core/ (core/task/task.h), before the rest of it is set:
// its machine, the worker's Host, its memory, files and sockets.
static void process_record(WorkerProcess *self);

// The process the thread that calls runs for (a guest thread's: `active`).
static WorkerProcess *active_process(void) { return worker_process(active->guest.task.process); }

// The calling thread's TLS, and its setting.
static uint64_t active_tls(void) { return engine->tls(active->engine); }
static void set_active_tls(uint64_t tls) { engine->set_tls(active->engine, tls); }

// `self`'s program is loaded: the process is of its ABI, with the signal return of its vDSO.
static void program_installed(WorkerProcess *self) {
    kernel_process_program_installed(&self->process, program_abi(self->image.machine), self->image.vdso);
}

// The thread starts at the program's entry in `self`'s engine.
static void set_entry_state(WorkerProcess *self, WindowsThread *thread, GuestAddress entry, GuestAddress sp) {
    engine->thread_entry(self->engine, thread->engine, entry, sp);
}

static void close_window(WindowsImage *image, WindowsWindow **window) {
    if (*window) windows_window_close(*window);
    free(*window);
    *window = NULL;
    image->memory.window = NULL;
}

// Whether each program of `in` has a window of its own (WindowsGuestEngine.window), which its load
// opens (build_first_program, exec_build).
static int own_windows(const WindowsGuestEngine *in) { return in->window.kind != WINDOW_SETTING_NONE; }

// The window programs of `in` go in: --debug window's, or the engine's own, also where the setting
// was made for another engine and this one does not run in such a window (chunked).
static const WindowSetting *window_setting(const WindowsGuestEngine *in) {
    return own_windows(in) && (worker.window.kind == WINDOW_SETTING_NONE ||
                               (in != engine && worker.window.kind != in->window.kind))
               ? &in->window
               : &worker.window;
}

// `image` is to hold a program of `abi`, which `in` runs, in a window of its own, *window, as the
// setting asks (none without one), before any of its memory: a 32-bit program's is its 4 GiB
// whatever the setting. NULL, or why not.
static const char *open_image(const WindowsGuestEngine *in, WindowsImage *image, WindowsWindow **window,
                              const GuestAbi *abi) {
    const char *failure = windows_image_set_abi(image, abi);
    const WindowSetting *setting = window_setting(in);
    if (failure || setting->kind == WINDOW_SETTING_NONE) return failure;
    const int narrow = guest_machine_is_32bit(abi->machine);
    const WindowSetting whole = {.kind = WINDOW_SETTING_LINEAR, .bytes = UINT64_C(4) << 30};
    if (!(*window = calloc(1, sizeof(**window)))) return "no memory for the guest window";
    failure = windows_window_open(*window, narrow ? &whole : setting);
    if (!failure) {
        if (narrow) (*window)->high = abi->task_size;
        image->memory.window = windows_window_view(*window);
        if (in->window_check) failure = in->window_check(image->memory.window);
    }
    if (failure) close_window(image, window);
    return failure;
}

// The window --debug window and window-fork ask for, or the engine's own, for the root or a fork
// child, once the switches are set and before any guest memory. NULL, or why there is none.
static const char *start_window(WorkerProcess *self) {
    const char *failure = window_setting_from_debug(&worker.window);
    if (failure) return failure;
    worker.fork_host = worker.window.fork_host;
    if (own_windows(engine)) {
        if (worker.fork_host) return "--debug window-fork=host: this guest's processes fork in their host process";
        if (worker.window.kind == WINDOW_SETTING_NONE) worker.window = engine->window;
    } else {
        failure = open_image(engine, &self->image, &self->window, engine->abi);
        if (failure || !self->image.memory.window) return failure;
    }
    return engine->window_start ? engine->window_start() : NULL;
}

static _Noreturn void exit_guest_thread(unsigned status);
static int ends_alone(const WorkerProcess *self);
static const KernelThreadHost thread_host;

// The thread's pending signals delivered, or the signal of its instruction's fault, with its guest
// registers in `regs`, under the delivery lock class (KSYS_LOCK_SIGNAL: the memory map for the
// signal frame, the dispositions); or its end, when another thread's execve ends it
// (kernel_exec_end_threads); or where it stays while its process is frozen (kernel_signal_park).
void windows_guest_safe_point(WindowsThread *thread, GuestContext *regs, const KernelGuestFault *fault) {
    kernel_thread_safe_point(&thread_host, &thread->guest.task, regs, fault);
}

_Noreturn void windows_guest_end_thread(WindowsThread *thread) {
    kernel_lock_release(&thread->guest.task);
    exit_guest_thread(0);
}

static int64_t finish_vfork(KernelTask *task, int64_t result);



// The vDSO page of `self` (its image.vdso), as it now is, kept by the clock keeper: of the host
// process's guest processes, the one that loaded a program last (refactor/22-single-process.md, 15.6).
static void keep_vdso_clock(WorkerProcess *self) {
    if (!self->image.vdso.value) { // an ARM program's: none
        guest_vdso_clock_detach(&self->image.memory);
        return;
    }
    const unsigned char *page = guest_memory_data(&self->image.memory, self->image.vdso.value);
    MmSpace space = windows_memory_space(&self->image.memory, &self->image.allocations);
    guest_vdso_clock_attach(&space, &self->process.locks.mm, self->image.vdso,
                            ((const VdsoClockData *)(page + VDSO_VVAR_OFFSET))->version);
}

static int64_t exec_inprocess(KernelTask *task, KernelProgram *program);

// What /proc shows as its own process's: the root's program (the file system's), for any other
// guest process of the host process none (core/fs/procfs.c has it from the process table).
static KernelBuiltinMounts *shown_vfs(const WorkerProcess *self) {
    return self == worker.root ? &worker.mounts.table.vfs : NULL;
}

// execve is core's (core/task/execve.h, refactor/35-exec-phases.md); the worker says how a vfork
// child's program starts elsewhere and how the image is built and replaced. The calling thread,
// whichever it is, runs the new program as the process's first.
typedef struct WorkerExec {
    WorkerProcess *self;
    WindowsImage candidate;
    GuestAddress entry, sp;
    // A program that needs the old one's addresses (a static program linked where this one is) is
    // built once the old one is gone, past the point of no return.
    int deferred;
    WindowsWindow *window; // the new program's own (own_windows), while it is not the process's
    // The engine that runs the new program: the worker's, or the one the process changes to
    // (change_engine), with the CPU that shows the guest.
    const WindowsGuestEngine *engine;
    GuestCpuModel cpu;
} WorkerExec;

// KernelExecHost.start_elsewhere: in a new guest process of this host process when it runs
// several; else the vfork child becomes a clean worker of its own, which runs the program.
static int exec_elsewhere(void *context, KernelTask *task, KernelProgram *program, KernelFiles **files,
                          int64_t *result) {
    (void)context, (void)files;
    if (worker.multi) {
        KernelProgram taken = *program;
        *program = (KernelProgram){0};
        *result = exec_inprocess(task, &taken);
        return 1;
    }
    KernelHandoffFiles handoff = socket_handoff(NULL);
    int64_t started = kernel_exec_record_start(task, program, &handoff, 0);
    *result = started < 0 ? started : finish_vfork(task, started);
    return 1;
}

static int build_program(const WindowsLoader *load, KernelProgram *program, WindowsImage *image,
                         GuestAddress *entry, GuestAddress *sp);
static void show_cpu(void);
static int open_engine(WorkerProcess *self, WindowsGuestShare share, const char **why);
static void close_engine(WorkerProcess *self);

// The CPU `next` shows a guest that was shown `worker.cpu`: the baseline of that name, or its
// default. NULL, or why there is none.
static const char *next_cpu(const WindowsGuestEngine *next, GuestCpuModel *cpu) {
    if (!next->configure(NULL, guest_cpu_baseline_name(worker.cpu.baseline), cpu)) return NULL;
    return next->configure(NULL, NULL, cpu);
}

// KernelExecHost.build: the new image beside the old one, whose stack it takes (the other threads
// are done with it); or in a window of its own, with a stack there.
static int exec_build(void *context, KernelTask *task, KernelProgram *program) {
    (void)task;
    WorkerExec *exec = context;
    const GuestMachine machine = program->image.machine;
    exec->engine = engine_for(machine);
    if (!exec->engine) return -LINUX_ENOEXEC;
    if (own_windows(exec->engine)) {
        exec->cpu = worker.cpu;
        if (exec->engine != engine && next_cpu(exec->engine, &exec->cpu)) return -LINUX_ENOEXEC;
        const WindowsLoader load = loader_of(exec->engine, &exec->cpu);
        exec->candidate = (WindowsImage){.memory = {.objects = exec->self->image.memory.objects}};
        if (open_image(exec->engine, &exec->candidate, &exec->window, program_abi_in(exec->engine, machine)))
            return -LINUX_ENOMEM;
        int error = build_program(&load, program, &exec->candidate, &exec->entry, &exec->sp);
        if (!error) return 0;
        windows_image_release(&exec->candidate);
        close_window(&exec->candidate, &exec->window);
        return error;
    }
    if (exec->engine != engine) return -LINUX_ENOEXEC; // an engine to change to has windows
    exec->deferred = windows_image_exec_overlaps(program, &exec->self->image);
    if (exec->deferred) return 0;
    return windows_image_exec_build(&loader, program, &exec->self->image, &exec->candidate, &exec->entry, &exec->sp);
}

// The process, whose image is the new program's already, goes on in exec->engine, for good: that one
// runs the old engine's programs too, and a fork stays in this host process from here on
// (windows_guest_syscall, start_inprocess). The process is the host process's only one: the engine it
// leaves has no space_fork. The calling thread, its only one, takes its new state here; the frames
// of the old engine's dispatcher stay under the new one's. NULL, or what failed, past the point of
// no return.
static const char *change_engine(WorkerExec *exec) {
    WorkerProcess *self = exec->self;
    const char *failure = NULL;
    AcquireSRWLockExclusive(&engine_kicks);
    worker.window = *window_setting(exec->engine);
    engine->thread_exit(active->engine);
    active->engine = NULL;
    close_engine(self);
    use_engine(exec->engine);
    worker.cpu = exec->cpu;
    show_cpu();
    worker.fork_host = 0;
    if (kernel_signal_set_cpu(&self->process, &worker.cpu)) failure = "the guest's CPU has no signal frame layout";
    if (!failure && !(active->engine = engine->thread_new(active))) failure = "no memory for the thread";
    if (!failure && open_engine(self, WINDOWS_GUEST_SHARE_NONE, &failure) && !failure) failure = "no memory for the engine";
    if (!failure) failure = engine->start(self->engine);
    if (!failure && engine->window_start) failure = engine->window_start();
    ReleaseSRWLockExclusive(&engine_kicks);
    active->engine_changed = 1;
    return failure;
}

// KernelExecHost.replace: the engine forgets the old program's code, the new image replaces the old,
// and the call ends in the new program's registers.
static int exec_replace(void *context, KernelTask *task, KernelProgram *program) {
    WorkerExec *exec = context;
    WorkerProcess *self = exec->self;
    engine->space_exec(self->engine);
    if (exec->deferred) {
        windows_image_exec_clear(&self->image);
        int error = windows_image_exec_build(&loader, program, &self->image, &exec->candidate, &exec->entry, &exec->sp);
        if (error) return error;
    }
    windows_image_exec_commit(&self->image, &exec->candidate, &self->program, program, shown_vfs(self));
    if (exec->window) {
        if (self->window) windows_window_close(self->window); // the old program's, empty now
        free(self->window);
        self->window = exec->window;
    }
    if (exec->engine != engine) {
        const char *failure = change_engine(exec);
        if (failure) {
            fprintf(stderr, "vmia: %s\n", failure);
            crash(windows_signal_exit_code(KERNEL_SIGSEGV));
        }
        task->regs = (GuestContext *)(void *)active->exec_regs;
    }
    keep_vdso_clock(self);
    program_installed(self);
    active->guest.clear_tid = 0;
    set_entry_state(self, active, exec->entry, exec->sp); // its TLS 0
    engine->thread_context(active->engine, task->regs);
    return 0;
}

static const KernelExecHost exec_host = {.start_elsewhere = exec_elsewhere, .build = exec_build, .replace = exec_replace};

static int64_t exec_guest(KernelTask *task, const uint64_t args[6]) {
    WorkerExec exec = {.self = worker_process(task->process)};
    return kernel_execve(task, task->process->files, &exec.self->image.memory, args, &exec_host, &exec);
}

static int64_t futex_guest(WorkerProcess *self, const uint64_t args[6]) {
    return kernel_futex_op(&self->futex, &self->image.memory, args, &kernel_block_hooks);
}

// ---- Threads and signals (host/win32/threads.h, host/win32/signals.h) -----------------------------------

// A thread the worker started (clone_thread, thread_start, restore_guest), once it may run.
static unsigned __stdcall enter_child(void *argument) {
    WindowsThread *thread = argument;
    if (WaitForSingleObject(thread->ready, INFINITE) != WAIT_OBJECT_0) ExitProcess(125);
    CloseHandle(thread->ready);
    if (thread->snapshot_staged && windows_snapshot_wait_release()) ExitProcess(125);
    active = thread;
    WorkerProcess *self = active_process();
    if (thread->first_of_process) {
        // A new guest process's first thread waits until its creator has listed it
        // (core/task/inprocess.h), and tells the process table its host thread, as
        // kernel_process_forked does.
        KernelTask *task = &thread->guest.task;
        kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
        kernel_lock_release(task);
        kernel_ptable_set_host(&worker.instance.local.processes, self->process.pid, (int64_t)GetCurrentProcessId(),
                               self->process.pid);
        if (thread->at_program) set_entry_state(self, thread, thread->entry, thread->sp);
    }
    if (engine->first_safe_point && kernel_signal_deliverable(&thread->guest.task))
        engine->first_safe_point(thread->engine);
    engine->run(thread->engine);
}

// A guest thread, empty, with the engine's state: NULL without memory.
static WindowsThread *new_thread(void) {
    WindowsThread *thread = calloc(1, sizeof(*thread));
    if (thread && !(thread->engine = engine->thread_new(thread))) {
        free(thread);
        return NULL;
    }
    return thread;
}

static void free_thread(WindowsThread *thread) {
    engine->thread_free(thread->engine);
    free(thread);
}

// A thread (HostTask.clone_thread): core/ checked the flags and writes the tid words
// (core/task/sys_process.h); args are KernelCloneArgs and the table's tid, which is also the host
// identity it returns (the thread registry knows the thread by it).
static int64_t clone_thread(const uint64_t args[6]) {
    enum { SETTLS = KERNEL_CLONE_SETTLS, CHILD_CLEARTID = KERNEL_CLONE_CHILD_CLEARTID };
    uint64_t flags = args[0];
    if (args[1] < 4096 || !mapped(&active_process()->image.memory, args[1] - 4096, 4096, GUEST_WRITE)) return -14;

    WindowsThread *child = new_thread();
    if (!child) return -12;
    child->ready = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!child->ready) {
        free_thread(child);
        return -11;
    }
    HANDLE ready = child->ready;
    WorkerProcess *self = active_process();
    if (engine->thread_clone(self->engine, child->engine, active->engine, active->guest.task.regs, args[1])) {
        CloseHandle(ready);
        free_thread(child);
        return -12;
    }
    engine->set_tls(child->engine, flags & SETTLS ? args[4] : active_tls());
    if (flags & CHILD_CLEARTID) child->guest.clear_tid = args[3];
    int32_t tid = windows_thread_add(&child->guest, &active->guest, (uint32_t)args[5], flags);
    if (tid < 0) {
        CloseHandle(ready);
        free_thread(child);
        return tid;
    }
    uintptr_t native = _beginthreadex(NULL, 0, enter_child, child, 0, NULL);
    if (!native) {
        windows_thread_remove(&child->guest);
        CloseHandle(ready);
        free_thread(child);
        return -11;
    }
    __atomic_store_n(&child->host, (HANDLE)native, __ATOMIC_RELEASE); // closed as the thread exits
    kernel_task_link(&child->guest.task); // under clone's locks; it can be interrupted now
    if (!SetEvent(ready)) ExitProcess(125);
    return tid;
}

// ---- Files -------------------------------------------------------------------------------------
//
// The guest's files are on core's mount table (core/fd/files.h), and core answers every file system
// call (core/fd/sys_file.h): the worker only says what is mounted where.

// The process /proc/self is: the calling thread's (a vfork child's on its thread).
static int64_t win_vfs_pid(void) { return kernel_current ? kernel_current->process->pid : worker.root->process.pid; }
static int64_t win_vfs_ppid(void) { return windows_instance_parent(&worker.instance, (int32_t)win_vfs_pid()); }

// The guest's file systems, from the sources in worker.mounts, for the root `self` of guest
// `machine`, with the CPU /proc/cpuinfo shows (show_cpu).
static const char *mount_file_systems(WorkerProcess *self, GuestMachine machine) {
    const char *failure = windows_mounts_mount(&worker.mounts, &self->kernel_files, &self->files, machine,
                                               &self->image.memory, win_vfs_pid, win_vfs_ppid, &kernel_block_hooks);
    if (!failure) {
        worker.mounts.table.vfs.proc.cpu_features = worker.cpu_features;
        worker.mounts.table.vfs.proc.cpu = &worker.cpu;
    }
    return failure;
}

// /proc/cpuinfo's Features of the CPU the guest is shown, once it is known.
static void show_cpu(void) { guest_cpu_features_text(&worker.cpu, worker.cpu_features, sizeof(worker.cpu_features)); }

// The root's descriptor table, with the worker's standard handles as 0, 1 and 2 unless a fork
// child adopts its parent's.
static void open_descriptor_table(WorkerProcess *self) {
    guest_fd_table_init(&self->files);
    windows_events_init(&self->files, kernel_block_hooks);
}

// The engine's settings, from the worker's options (--insn-policy, --cpu): the CPU the guest is
// shown (abi/cpu_model.h), which a named baseline also holds it to, and /proc/cpuinfo's Features of
// it. NULL, or what failed.
static const char *configure_engine(const WindowsWorkerOptions *options) {
    const char *failure = engine->configure(options->start.insn_policy, options->start.cpu, &worker.cpu);
    if (!failure) show_cpu();
    return failure;
}

// ---- fork ---------------------------------------------------------------------------------------
//
// A child process is a new worker started from a snapshot of this one (host/win32/fork.h): the
// guest's memory, the calling thread's registers, the file descriptors that can live in another
// process (PART_HANDOFF and its handles, core/task/exec_record.h), the signal dispositions, and what the
// worker keeps about them. The calling thread is the child's only one.
//
// A vfork child's execve starts a clean worker from its exec record instead (HostProc.start_exec,
// core/task/exec_record.h): the snapshot has the worker's settings and the instance (PART_PROCESS,
// PART_BROKER, PART_EGRESS, PART_DNS) and the record (PART_HANDOFF), but no memory and no thread.
// The new worker runs the record's program as a first program (start_record).
//
// vmia exec's process (core/instance/control.h) starts the same way, from the request
// (PART_REQUEST, ControlExec's bytes) in place of an exec record: a clean worker whose standard
// handles are the client's (spawn_outside, start_outside).

enum {
    PART_PROCESS = 1, PART_THREAD, PART_HANDOFF, PART_ALLOCATIONS, PART_ARGV, PART_EGRESS, PART_BROKER, PART_DNS,
    PART_HANDLES, PART_SOCKETS, PART_REQUEST, PART_IMAGES
};

static KernelHandoffFiles socket_handoff(const WindowsSnapshotView *view) {
    KernelHandoffFiles handoff = windows_file_handoff;
    handoff.open_socket = windows_socket_handoff_open;
    if (view) {
        handoff.guest_sockets = &worker.root->sockets;
        handoff.socket_packets = windows_snapshot_find(view, PART_SOCKETS, &handoff.socket_packets_size);
    }
    return handoff;
}

typedef struct {
    int32_t pid;        // the child's guest pid
    uint32_t engine;    // the parent's, which the child starts in: its index in engines
    uint32_t trace_mask;
    uint32_t debug_count; // the debugging switches, each ended by a NUL
    char debug[DEBUG_BYTES];
    GuestCpuModel cpu;
    unsigned char settings[ENGINE_SETTINGS_BYTES]; // the engine's (save_settings), not aligned
    uint64_t processes; // the process table's section, inherited (host/win32/children.h)
    int64_t clock_offset; // the instance's (core/task/clock.h), which a restore may have set
    WindowsMountsRecord mounts;
    // A fork child's alone, from here on.
    uint64_t brk_start, brk, vdso, vdso_sigreturn;
    char cwd[KERNEL_PATH_MAX];
    uint32_t umask;
    // The program: its paths, and its file when that is a host file (else opened again by path).
    uint32_t executable_inherited;
    WindowsFileRecord executable;
    char exec_path[KERNEL_PATH_MAX], program_path[KERNEL_PATH_MAX];
    LinuxSigAction actions[64];
} ForkProcess;

// The private fork snapshot holds guest addresses only. The new worker owns its
// reservations, and never inherits the parent's host pointers or ELF parsing plans.
typedef struct {
    uint64_t base, low, size;
} ForkImage;

static int write_fork_images(void *out, const void *context, size_t size, uint32_t pid) {
    (void)pid;
    const WindowsMappedElf *mapped = context;
    ForkImage *records = out;
    for (size_t i = 0; i < size / sizeof(*records); ++i)
        records[i] = (ForkImage){.base = (uintptr_t)mapped[i].base, .low = mapped[i].low, .size = mapped[i].size};
    return 0;
}

typedef struct {
    uint64_t clear_tid;
    uint64_t set_tid; // CLONE_CHILD_SETTID: where the child writes its tid, or 0
    uint64_t signal_mask;
    LinuxStackT altstack;
    // The engine's record of the thread (fork_thread_save): its registers and its TLS. Not aligned:
    // a snapshot's parts are not.
    unsigned char engine[ENGINE_FORK_THREAD_BYTES];
} ForkThread;

static uint32_t engine_index(void) {
    uint32_t index = 0;
    while (engines[index] != engine) ++index;
    return index;
}

// What every child worker takes: the worker's settings, in `process` for guest process `pid`, and
// the instance it joins.
static int snapshot_worker(WindowsSnapshot *snapshot, ForkProcess *process, int32_t pid) {
    *process = (ForkProcess){
        .pid = pid, .engine = engine_index(), .processes = (uintptr_t)windows_process_table_section(),
        .debug_count = debug_count, .cpu = worker.cpu,
        .trace_mask = linux_trace_mask(), .clock_offset = kernel_clock_offset_ns(),
    };
    if (engine->save_settings) engine->save_settings(process->settings);
    memcpy(process->debug, debug_text, sizeof(process->debug));
    int error = windows_mounts_inherit(&worker.mounts, snapshot, &process->mounts);
    if (!error) error = windows_snapshot_inherit(snapshot, windows_process_table_section());
    const char *broker = windows_broker_joined();
    if (!error) error = windows_snapshot_add(snapshot, PART_BROKER, broker, strlen(broker) + 1);
    if (!error && worker.instance.egress_setting)
        error = windows_snapshot_add(snapshot, PART_EGRESS, worker.instance.egress_setting, strlen(worker.instance.egress_setting) + 1);
    if (!error && worker.instance.dns_setting)
        error = windows_snapshot_add(snapshot, PART_DNS, worker.instance.dns_setting, strlen(worker.instance.dns_setting) + 1);
    return error;
}

// A finished stream (core/task/exec_record.h) and its handles, which the child inherits.
static int snapshot_handoff(WindowsSnapshot *snapshot, const KernelHandoff *handoff) {
    int error = 0;
    for (size_t index = 0; !error && index < handoff->handle_count; ++index)
        error = windows_snapshot_inherit(snapshot, (HANDLE)(uintptr_t)handoff->handles[index]);
    if (!error) error = windows_snapshot_add(snapshot, PART_HANDOFF, handoff->data, handoff->size);
    if (!error && handoff->handle_count)
        error = windows_snapshot_add(snapshot, PART_HANDLES, handoff->handles,
                                     handoff->handle_count * sizeof(*handoff->handles));
    if (!error)
        error = windows_socket_handoff_add(snapshot, PART_SOCKETS, handoff->sockets, handoff->socket_count);
    return error;
}

// Starts the worker `snapshot` describes, as guest process `pid`. It starts suspended, and runs
// once the table knows its host process: whatever ends it, the broker, which the job tells,
// reports it (host/win32/children.h). Returns its Windows process id, its host identity, or a
// negative errno.
static int64_t spawn_worker(WindowsSnapshot *snapshot, int32_t pid) {
    HANDLE child = NULL, child_thread = NULL;
    int32_t host = 0;
    int error = windows_snapshot_spawn(snapshot, &child, &child_thread, &host);
    if (error) return error;
    kernel_ptable_set_host(&worker.instance.local.processes, pid, host, 0);
    ResumeThread(child_thread);
    CloseHandle(child_thread);
    CloseHandle(child);
    return host;
}

// Starts guest process `pid`, a process that is the one `task` runs for (this one, or the vfork
// child on its thread: its descriptors, file state and dispositions) but for its thread: `regs` at
// the call, in which fork returns 0, the stack and TLS `request` asks for, and its tid words. Returns its Windows process id, its host identity, or a negative errno.
static int64_t spawn_child(KernelTask *task, int32_t pid, const GuestContext *regs, uint64_t tls,
                           const KernelCloneArgs *request) {
    static ForkThread thread; // as `process`
    thread = (ForkThread){.clear_tid = request->flags & KERNEL_CLONE_CHILD_CLEARTID ? request->child_tid : 0,
                          .set_tid = request->flags & KERNEL_CLONE_CHILD_SETTID ? request->child_tid : 0,
                          .signal_mask = task->signal_mask, .altstack = task->altstack};
    int saved = engine->fork_thread_save(active->engine, regs, request->stack, tls, thread.engine);
    if (saved) return saved;
    WorkerProcess *self = worker_process(task->process);
    WindowsImage *image = &self->image;
    // Linux gives the child a copy of the forking thread's files, which are its own, not its
    // process's, once it unshared them (CLONE_FS, CLONE_FILES, a mount namespace: sys_task.h): the
    // child's descriptors, cwd, umask and namespace are written from those.
    KernelFiles *kernel_files = kernel_task_files(task);
    WindowsSnapshot *snapshot = windows_snapshot_new();
    static ForkProcess process; // big, and only the forking thread writes it, under KSYS_LOCK_ALL
    int error = snapshot ? snapshot_worker(snapshot, &process, pid) : -LINUX_ENOMEM;
    process.brk_start = image->brk_start;
    process.brk = image->brk;
    process.vdso = image->vdso.value;
    process.vdso_sigreturn = self->process.vdso_sigreturn;
    process.umask = kernel_files->fs->umask;
    const KernelExec *exec = &self->program.exec;
    strcpy(process.exec_path, exec->path);
    strcpy(process.program_path, exec->program);
    strcpy(process.cwd, kernel_files->fs->cwd.path);
    kernel_signal_copy_actions(task->process, process.actions);
    if (request->flags & KERNEL_CLONE_CLEAR_SIGHAND) kernel_signal_clear_actions(process.actions);

    size_t allocation_count = windows_allocations_list(image->allocations, &image->memory, NULL, 0);
    WindowsAllocationRecord *allocations = malloc((allocation_count ? allocation_count : 1) * sizeof(*allocations));
    // The instance counts the child among the holders of the files it inherits from now on, and
    // of the objects its memory maps.
    int prepared = error ? error : kernel_files_fork_prepare(kernel_files, pid, 0);
    int held = prepared ? prepared : kernel_objects_fork(&image->memory, pid, 0);
    KernelHandoffFiles transport = socket_handoff(NULL);
    KernelHandoff handoff;
    kernel_handoff_init(&handoff, &transport);
    size_t argv_size = 0;
    for (size_t index = 0; index < exec->argc; ++index) argv_size += strlen(exec->argv[index]) + 1;
    char *argv = malloc(argv_size ? argv_size : 1);
    if (!error) error = prepared ? prepared : held ? held : !allocations || !argv ? -LINUX_ENOMEM : 0;
    for (size_t index = 0, at = 0; argv && index < exec->argc; ++index) {
        size_t length = strlen(exec->argv[index]) + 1;
        memcpy(argv + at, exec->argv[index], length);
        at += length;
    }
    if (!error) {
        windows_allocations_list(image->allocations, &image->memory, allocations, allocation_count);
        error = kernel_handoff_put_files(&handoff, kernel_files, 0);
        if (!error) error = kernel_handoff_finish(&handoff);
    }
    // Shared mappings: the child maps their sections again.
    for (size_t index = 0; !error && index < allocation_count; ++index) {
        if (allocations[index].section)
            error = windows_snapshot_inherit(snapshot, (HANDLE)(uintptr_t)allocations[index].section);
        if (!error && allocations[index].file)
            error = windows_snapshot_inherit(snapshot, (HANDLE)(uintptr_t)allocations[index].file);
    }
    if (!error && exec->file) {
        int inherited = windows_file_inherit(guest_file_resource(exec->file), &process.executable);
        if (inherited < 0) error = inherited;
        else if ((process.executable_inherited = (uint32_t)inherited))
            error = windows_snapshot_inherit(snapshot, (HANDLE)(uintptr_t)process.executable.handle);
    }
    if (!error) error = windows_snapshot_add(snapshot, PART_ARGV, argv, argv_size);
    if (!error) error = windows_snapshot_add(snapshot, PART_PROCESS, &process, sizeof(process));
    if (!error) error = windows_snapshot_add(snapshot, PART_THREAD, &thread, sizeof(thread));
    if (!error) error = windows_snapshot_add_prepared(snapshot, PART_IMAGES, image->mapped,
                                                     image->mapped_count * sizeof(ForkImage), write_fork_images);
    if (!error) error = snapshot_handoff(snapshot, &handoff);
    if (!error) error = windows_snapshot_add(snapshot, PART_ALLOCATIONS, allocations,
                                             allocation_count * sizeof(*allocations));
    if (!error) error = windows_snapshot_add_memory(snapshot, &image->memory);
    int64_t host = error ? error : spawn_worker(snapshot, pid);
    if (host > 0) kernel_files_after_fork(kernel_files, 0);
    else if (!prepared) kernel_files_fork_prepare(kernel_files, pid, 1);
    if (host <= 0 && !held) kernel_objects_fork(&image->memory, pid, 1);
    kernel_handoff_release(&handoff);
    if (process.executable_inherited) CloseHandle((HANDLE)(uintptr_t)process.executable.handle);
    windows_snapshot_free(snapshot);
    free(argv);
    free(allocations);
    return host;
}

// HostProc.start_exec: a clean worker that runs exec record `record` as guest process `pid`.
static int64_t start_exec(KernelTask *task, int32_t pid, const KernelHandoff *record, KernelExecStart *start) {
    (void)task;
    (void)start; // answers at once
    WindowsSnapshot *snapshot = windows_snapshot_new();
    static ForkProcess process; // as spawn_child's
    int error = snapshot ? snapshot_worker(snapshot, &process, pid) : -LINUX_ENOMEM;
    if (!error) error = windows_snapshot_add(snapshot, PART_PROCESS, &process, sizeof(process));
    if (!error) error = snapshot_handoff(snapshot, record);
    int64_t host = error ? error : spawn_worker(snapshot, pid);
    windows_snapshot_free(snapshot);
    return host;
}

// vmia exec (WindowsControlSpawn, host/win32/control.h): a clean worker that starts guest process
// `pid`, which has no parent in the instance, from `request`, with `streams` as its standard
// handles. It runs once the table knows its host process, as spawn_worker's. On the control
// thread, beside the guest's threads: what it reads of the worker (snapshot_worker) is what every
// child worker takes, which does not change once the instance runs.
static int spawn_outside(int32_t pid, const void *request, size_t size, HANDLE streams[3], HANDLE *started) {
    WindowsSnapshot *snapshot = windows_snapshot_new();
    ForkProcess *process = malloc(sizeof(*process)); // not start_exec's: that is the guest's forks'
    int error = snapshot && process ? snapshot_worker(snapshot, process, pid) : -LINUX_ENOMEM;
    if (!error) error = windows_snapshot_add(snapshot, PART_PROCESS, process, sizeof(*process));
    if (!error) error = windows_snapshot_add(snapshot, PART_REQUEST, request, size);
    if (!error) error = windows_snapshot_streams(snapshot, streams);
    HANDLE child = NULL, child_thread = NULL;
    int32_t host = 0;
    if (!error) error = windows_snapshot_spawn(snapshot, &child, &child_thread, &host);
    if (!error) {
        kernel_ptable_set_host(&worker.instance.local.processes, pid, host, 0);
        ResumeThread(child_thread);
        CloseHandle(child_thread);
        *started = child;
    }
    windows_snapshot_free(snapshot);
    free(process);
    return error;
}

// vfork (core/task/vfork.h): the child runs on the calling thread, as a process of its own
// (WindowsVfork: its KernelProcess, descriptor table and file state), until it calls execve,
// exits or a signal ends it. Its execve starts a clean worker of its own from its exec record
// (kernel_exec_record_start, start_exec), which runs the program; its exit, and a signal's default
// action, end it in the process table alone (end_vfork), a host process being of no use to it.
// Then the thread is the parent's again (finish_vfork). The parent's other threads go on as the
// parent meanwhile. The thread moves between the two under the locks of KSYS_LOCK_ALL, which keep
// out the relay that posts the signals other processes send (kernel_signal_relay).
static int64_t start_vfork(KernelTask *task, const KernelCloneArgs *request) {
    WindowsVfork *child = calloc(1, sizeof(*child));
    if (!child) return -LINUX_ENOMEM;
    child->tls = active_tls();
    child->clear_tid = active->guest.clear_tid;
    int error = kernel_vfork_start(task, &child->child, request->flags, NULL);
    if (error) {
        free(child);
        return error;
    }
    if (request->flags & KERNEL_CLONE_SETTLS) set_active_tls(request->tls);
    active->guest.clear_tid = request->flags & KERNEL_CLONE_CHILD_CLEARTID ? request->child_tid : 0;
    if (request->stack) task->process->abi->set_stack_pointer(task->regs, request->stack);
    return 0;
}

// The vfork child became host process `result` (or failed to, a negative errno), or ended in the
// table (kernel_vfork_exit): the thread is the parent's again, with its registers. Returns what
// the parent's clone returns: the child's pid, or a negative errno.
static int64_t finish_vfork(KernelTask *task, int64_t result) {
    WindowsVfork *child = (WindowsVfork *)kernel_vfork_child(task->process);
    kernel_vfork_join(task, &result);
    set_active_tls(child->tls);
    active->guest.clear_tid = child->clear_tid;
    if (kernel_vfork_release(&child->child)) free(child); // else a signalfd still names it
    return result;
}

// The vfork child ends with wait status `status`, in the table alone. With the locks of
// KSYS_LOCK_ALL. Returns what the parent's clone returns.
static int64_t end_vfork(KernelTask *task, int32_t status) {
    kernel_vfork_exit(task, status);
    return finish_vfork(task, 0);
}

// fork (HostTask.fork): args are KernelCloneArgs and the child's guest pid. Returns the child's host
// identity, or 0 as a vfork child starts.
static int64_t fork_process(KernelTask *task, const uint64_t args[6]) {
    KernelCloneArgs request = {.flags = args[0], .stack = args[1], .parent_tid = args[2],
                               .child_tid = args[3], .tls = args[4]};
    GuestContext *regs = task->regs;
    if (!regs) return -LINUX_ENOSYS;
    if (request.flags & KERNEL_CLONE_VM) return start_vfork(task, &request);
    if (worker.multi) return kernel_inprocess_fork(worker.inprocess, task, &request, (int32_t)args[5]);
    if (!engine->fork_thread_save) return -LINUX_ENOSYS;
    // The fork handoff has no filter record. Refuse creating an unfiltered child.
    if (kernel_seccomp_mode(task)) return -LINUX_ENOTSUP;
    return spawn_child(task, (int32_t)args[5], regs,
                       request.flags & KERNEL_CLONE_SETTLS ? request.tls : active_tls(), &request);
}

// ---- Guest processes in this host process (refactor/22-single-process.md, section 15) ----------
//
// With guest windows (--debug window), a fork makes the child in this host process, and a vfork
// child's execve starts its program in a new guest process here: core does it
// (core/task/inprocess.h), with what this worker gives it (inprocess_ops): a WorkerProcess with a
// window of its own and the engine of it, the engine's fork of a thread, the program's load, a host
// thread to start. The root, the guest process the host process was started for, ends the host
// process when it ends, as without windows (it is the instance's first: the instance ends with it);
// any other ends alone: its threads end as they reach the kernel, and the last one lets go of the
// process (kernel_inprocess_end). A host fork here is a new worker started from a snapshot
// (spawn_child): 26 to 70 ms on Windows, about 100 ms under wine.

static int ends_alone(const WorkerProcess *self) { return kernel_inprocess_ends_alone(worker.inprocess, &self->process); }

// HostProc.end_alone (host/win32/signals.h).
static int end_alone_signal(KernelProcess *process, int signal) {
    return kernel_inprocess_end_signal(worker.inprocess, process, signal);
}

static KernelInprocessChild child_of(WorkerProcess *self) {
    return (KernelInprocessChild){.process = &self->process, .task = &self->main_thread.guest.task,
                                  .files = &self->files, .kernel_files = &self->kernel_files, .host = self};
}

static WorkerProcess *make_process(void);
static void free_process(WorkerProcess *self);
static int build_first_program(WorkerProcess *self, GuestAddress *entry, GuestAddress *sp);

// KernelInprocessOps.process_new: a WorkerProcess with an empty window like the creator's, its futex
// table, and the engine of it.
static int process_new(void *context, KernelTask *creator, KernelInprocessChild *out) {
    (void)context;
    WorkerProcess *child = make_process();
    if (!child) return -LINUX_ENOMEM;
    if (equip_process(child)) {
        free(child);
        return -LINUX_ENOMEM;
    }
    const WorkerProcess *from = worker_process(creator->process);
    if (open_image(engine, &child->image, &child->window, program_abi(from->image.machine)) || !child->window) {
        free_process(child);
        return -LINUX_ENOMEM;
    }
    child->image.memory.objects = from->image.memory.objects;
    kernel_futex_init(&child->futex);
    kernel_futex_share(&child->futex, from->futex.shared);
    kernel_futex_table_words(&child->futex_words, &child->futex, &kernel_block_hooks, 1);
    child->process.futex_words = &child->futex_words;
    const char *why;
    if (open_engine(child, WINDOWS_GUEST_SHARE_NONE, &why)) {
        close_window(&child->image, &child->window);
        free_process(child);
        return -LINUX_ENOMEM;
    }
    *out = child_of(child);
    return 0;
}

static MmSpace process_space(void *context, KernelProcess *process) {
    (void)context;
    WorkerProcess *self = worker_process(process);
    return kernel_image_space(windows_memory_space(&self->image.memory, &self->image.allocations), self->image.machine);
}

// KernelInprocessOps.space_forked: the heap and the vDSO are the
// child's as the parent's (as a host fork's child gets them, restore_fork); its stack outlives its
// program, as the loader's own does (windows_allocations_keep).
static void space_forked(void *context, KernelInprocessChild *child, KernelProcess *parent) {
    (void)context;
    WorkerProcess *self = child->host;
    const WindowsImage *from = &worker_process(parent)->image;
    WindowsImage *image = &self->image;
    image->brk_start = from->brk_start;
    image->brk = from->brk;
    image->vdso = from->vdso;
    const GuestRegion *stack = &image->memory.stack;
    windows_allocations_keep(&image->memory, &image->allocations, stack->start.value, stack->size);
}

// KernelInprocessOps.thread_fork: the engine's fork of the calling thread, with its TLS and its
// clear-tid word as clone asks.
static int thread_fork(void *context, KernelTask *parent, KernelInprocessChild *child, const KernelCloneArgs *request) {
    (void)context;
    WorkerProcess *self = child->host, *from = worker_process(parent->process);
    // This hook can report allocation failure to core, which discards the child.
    // The copied pages are owned by the child's address space (mm_fork_copy).
    WindowsImage *image = &self->image;
    int error = windows_image_reserve(image, from->image.mapped_count);
    if (error) return error;
    for (size_t i = 0; i < from->image.mapped_count; ++i) {
        const WindowsMappedElf *elf = &from->image.mapped[i];
        image->mapped[i] = (WindowsMappedElf){.base = elf->base, .low = elf->low, .size = elf->size, .allocated = 1};
    }
    image->mapped_count = from->image.mapped_count;
    WindowsThread *first = &self->main_thread;
    first->guest.clear_tid = request->flags & KERNEL_CLONE_CHILD_CLEARTID ? request->child_tid : 0;
    // The child's engine starts from what its parent's shares.
    engine->space_fork(self->engine, from->engine);
    return engine->thread_fork(self->engine, first->engine, active->engine, request->stack,
                               request->flags & KERNEL_CLONE_SETTLS ? request->tls : active_tls());
}

// KernelInprocessOps.load: `program`, a KernelProgram prepared, is the child's from now on: its
// stack, and the program's image on it, in the child's window, for its first thread to start at.
static int load_program(void *context, KernelInprocessChild *child, void *program) {
    (void)context;
    WorkerProcess *self = child->host;
    self->program = *(KernelProgram *)program;
    WindowsThread *first = &self->main_thread;
    int error = build_first_program(self, &first->entry, &first->sp);
    if (!error) keep_vdso_clock(self);
    return error;
}

static unsigned __stdcall enter_child(void *argument);

// KernelInprocessOps.thread_start: the child's first thread, on a host thread of its own.
static int64_t thread_start(void *context, KernelInprocessChild *child, int at_program) {
    (void)context;
    WorkerProcess *self = child->host;
    WindowsThread *first = &self->main_thread;
    first->first_of_process = 1;
    first->at_program = at_program;
    if (!(first->ready = CreateEventW(NULL, FALSE, FALSE, NULL))) return -LINUX_EAGAIN;
    windows_threads_start(&first->guest, &self->process);
    uintptr_t native = _beginthreadex(NULL, 0, enter_child, first, 0, NULL);
    if (!native) {
        windows_thread_remove(&first->guest);
        CloseHandle(first->ready);
        return -LINUX_EAGAIN;
    }
    __atomic_store_n(&first->host, (HANDLE)native, __ATOMIC_RELEASE); // closed as the thread exits
    kernel_task_link(&first->guest.task);
    if (!SetEvent(first->ready)) ExitProcess(125);
    return (int64_t)GetCurrentProcessId();
}

// KernelInprocessOps.process_release: its engine closed (for another process to take), its memory
// and window given back, its program, and the process itself unless a signalfd another process
// inherited still names it (core/task/signalfd.h).
static void process_release(void *context, KernelInprocessChild *child) {
    (void)context;
    WorkerProcess *self = child->host;
    close_engine(self);
    windows_image_release(&self->image);
    close_window(&self->image, &self->window); // kept for the next process (guest_window_close)
    kernel_program_release(&self->program);
    if (!self->process.signalfds) free_process(self);
}

static const KernelInprocessOps inprocess_ops = {
    .process_new = process_new, .space = process_space, .space_forked = space_forked, .thread_fork = thread_fork,
    .load = load_program, .thread_start = thread_start, .process_release = process_release,
};

// execve of a vfork child (exec_guest, with `program` prepared and nothing ended yet): the clone's
// result, as finish_vfork's.
static int64_t exec_inprocess(KernelTask *task, KernelProgram *program) {
    int64_t started = kernel_inprocess_exec(worker.inprocess, task, &program->exec, program);
    if (started < 0) {
        kernel_program_release(program);
        return started;
    }
    return finish_vfork(task, started);
}

// The last thread of `self`, which ends alone, ended (exit_guest_thread).
static void end_alone_process(WorkerProcess *self) {
    KernelInprocessChild child = child_of(self);
    kernel_inprocess_end(worker.inprocess, &child, self->exit_code);
}

// Makes `self`, the root, a process of the instance whose table is in `section` and whose broker
// answers at `broker`, with what of it is the instance's (host/win32/instance.h): its first process,
// or fork child `pid`. Its first thread is main_thread.
static int join_instance(WorkerProcess *self, void *section, const char *broker, int32_t pid) {
    const WindowsInstanceMember member = {
        .process = &self->process, .memory = &self->image.memory, .futex = &self->futex,
        .futex_words = &self->futex_words, .mounts = &worker.mounts, .files = &self->kernel_files};
    int error = windows_instance_open(&worker.instance, section, broker, &member, &kernel_block_hooks);
    if (error) return error;
    KernelTask *task = &self->main_thread.guest.task;
    *task = (KernelTask){.process = &self->process};
    return windows_instance_join(&worker.instance, task, pid, &self->program.exec);
}

// What every child worker starts with (snapshot_worker): its settings, its mounts, and the instance
// it joins as guest process process->pid. Returns NULL or what failed.
static const char *restore_worker(WorkerProcess *self, const WindowsSnapshotView *view, const ForkProcess *process) {
    size_t size;
    linux_trace_set_mask(process->trace_mask);
    worker.cpu = process->cpu;
    show_cpu();
    if (engine->load_settings) engine->load_settings(process->settings);
    kernel_clock_set_offset_ns(process->clock_offset);
    open_descriptor_table(self);
    windows_mounts_adopt(&worker.mounts, &process->mounts);
    const char *failure = mount_file_systems(self, engine->machine);
    if (failure) return failure;

    process_record(self);
    self->process.vdso_sigreturn = process->vdso_sigreturn;
    if (kernel_signal_set_cpu(&self->process, &worker.cpu)) return "the fork snapshot's CPU has no signal frame layout";
    const char *egress = windows_snapshot_find(view, PART_EGRESS, &size);
    if (egress && (!size || egress[size - 1])) return "fork snapshot with a malformed egress setting";
    const char *dns = windows_snapshot_find(view, PART_DNS, &size);
    if (dns && (!size || dns[size - 1])) return "fork snapshot with malformed DNS rules";
    if ((failure = windows_instance_configure(&worker.instance, egress, dns))) return failure;
    const char *broker = windows_snapshot_find(view, PART_BROKER, &size);
    if (!broker || !size || broker[size - 1]) return "fork snapshot without its broker";
    if (join_instance(self, (HANDLE)(uintptr_t)process->processes, broker, process->pid))
        return "cannot set up the process's instance";
    return NULL;
}

// The handles of the snapshot's stream (PART_HANDLES), as the child inherited them.
static const int64_t *handoff_handles(const WindowsSnapshotView *view, size_t *count) {
    size_t size = 0;
    const int64_t *handles = windows_snapshot_find(view, PART_HANDLES, &size);
    *count = handles ? size / sizeof(*handles) : 0;
    return handles;
}

// The fork child's start: everything the snapshot says, put back where it was. Returns only on
// failure, with a message.
static const char *restore_fork(WorkerProcess *self, const WindowsSnapshotView *view, const ForkThread **thread) {
    size_t size;
    const ForkProcess *process = windows_snapshot_find(view, PART_PROCESS, &size);
    if (!process || size != sizeof(*process)) return "fork snapshot without its process";
    *thread = windows_snapshot_find(view, PART_THREAD, &size);
    if (!*thread || size != sizeof(**thread)) return "fork snapshot without its thread";
    if (windows_snapshot_restore_memory(view, &self->image.memory, windows_image_data_protection))
        return "an address of the parent is taken in the child";

    self->image.brk_start = process->brk_start;
    self->image.brk = process->brk;
    self->image.vdso = (GuestAddress){process->vdso};
    const ForkImage *images = windows_snapshot_find(view, PART_IMAGES, &size);
    if (!images || size % sizeof(*images)) return "fork snapshot with a malformed image table";
    size_t count = size / sizeof(*images);
    if (windows_image_reserve(&self->image, count)) return "cannot allocate the fork image table";
    for (size_t i = 0; i < count; ++i)
        self->image.mapped[i] = (WindowsMappedElf){.base = (unsigned char *)(uintptr_t)images[i].base,
                                                   .low = images[i].low, .size = (size_t)images[i].size};
    self->image.mapped_count = count;
    const WindowsAllocationRecord *allocations = windows_snapshot_find(view, PART_ALLOCATIONS, &size);
    if (allocations && windows_allocations_adopt(allocations, size / sizeof(*allocations), &self->image.memory,
                                                 windows_image_data_protection, &self->image.allocations))
        return "a shared mapping of the parent cannot be mapped in the child";
    const char *failure = restore_worker(self, view, process);
    if (failure) return failure;
    memcpy(self->process.actions, process->actions, sizeof(process->actions));
    // The descriptors, the working directory and the program once the tmpfs mounts are the
    // instance's (windows_instance_open).
    size_t handle_count;
    const int64_t *handles = handoff_handles(view, &handle_count);
    const void *handoff = windows_snapshot_find(view, PART_HANDOFF, &size);
    KernelHandoffFiles transport = socket_handoff(view);
    if (!handoff || kernel_handoff_get_files(handoff, size, &self->kernel_files, &self->process,
                                             &transport, handles, handle_count))
        return "cannot adopt the file descriptors";
    kernel_files_chdir(&self->kernel_files, process->cwd);
    self->kernel_files.fs->umask = process->umask;

    // The program, as /proc/self shows it.
    KernelExec *exec = &self->program.exec;
    memcpy(exec->path, process->exec_path, sizeof(exec->path));
    memcpy(exec->program, process->program_path, sizeof(exec->program));
    if (process->executable_inherited) {
        GuestFdResource resource;
        if (!windows_file_adopt(&process->executable, &kernel_block_hooks, &resource))
            exec->file = guest_file_create(&self->files, resource);
    } else {
        kernel_files_open(&self->kernel_files, exec->program, KOPEN_RDONLY, &exec->file);
    }
    const char *argv = windows_snapshot_find(view, PART_ARGV, &size);
    size_t argc = 0;
    for (size_t at = 0; argv && at < size; at += strlen(argv + at) + 1) ++argc;
    if (!(exec->argv = calloc(argc + 1, sizeof(*exec->argv)))) return "cannot allocate the arguments";
    for (size_t at = 0; exec->argc < argc; at += strlen(argv + at) + 1)
        if (!(exec->argv[exec->argc++] = _strdup(argv + at))) return "cannot allocate the arguments";
    kernel_program_show(&worker.mounts.table.vfs, &self->program);
    // The open files learn of the fork once the process is guest process `pid`.
    kernel_files_after_fork(&self->kernel_files, 1);
    return NULL;
}

// The test-only operation (core/guest.h), in the engine-test build: a descriptor's host handle,
// or one imported from another process of the instance through its broker.
static int64_t test_handle(GuestFdTable *files, const uint64_t args[6]) {
#ifdef ELF_RUNTIME_ENGINE_TEST
    if (args[0] == GUEST_TEST_HOST_HANDLE) {
        const GuestFdResource *file = guest_fd_get(files, (int)args[1]);
        HANDLE handle = file ? windows_file_handle(file) : NULL;
        return handle ? (int64_t)(uintptr_t)handle : -LINUX_EBADF;
    }
    Instance *instance = kernel_current->process->instance;
    int64_t handle;
    int error = instance->import_handle(instance, (int32_t)args[2], (int64_t)args[3], &handle);
    GuestFdResource file;
    if (!error) error = instance->open_handle(instance, handle, KOPEN_RDWR, &file);
    return error ? error : guest_fd_add(files, file, GUEST_FD_CLOEXEC);
#else
    (void)files, (void)args;
    return -LINUX_ENOSYS;
#endif
}

// A change to [address, address + size) of `self`'s memory, before it is made: the engine's.
static void memory_change(WorkerProcess *self, uint64_t address, uint64_t size) {
    if (engine->memory_change && size) engine->memory_change(self->engine, address, size);
}

// ---- The worker's part of its processes' Host (core/host.h) --------------------------------------

static WorkerProcess *process_of(KernelTask *task) { return worker_process(task->process); }

static int64_t mem_map(KernelTask *task, const uint64_t args[6]) {
    WorkerProcess *self = process_of(task);
    int64_t address = windows_image_mmap(&loader, &self->image, files_of(task), args);
    // A library the loader mapped is an image (host/win32/image.c, map_library), whose code the
    // instance's processes share.
    enum { MAP_ANONYMOUS = 0x20 };
    if (address >= 0 && !(args[3] & MAP_ANONYMOUS) && engine->mapped_image)
        engine->mapped_image(self->engine, (uint64_t)address, args[1]);
    return address;
}

static int64_t mem_protect(KernelTask *task, uint64_t address, uint64_t size, uint64_t prot) {
    WorkerProcess *self = process_of(task);
    memory_change(self, address, size);
    return windows_mprotect(&self->image.memory, &self->image.allocations, address, size, prot);
}

static int64_t mem_sync(KernelTask *task, uint64_t address, uint64_t size, uint64_t flags) {
    WorkerProcess *self = process_of(task);
    return windows_msync(&self->image.memory, &self->image.allocations, address, size, flags);
}

// Futex waiters on memory that is unmapped or moved keep waiting until they are woken or time out,
// as on Linux: the futex table is keyed by address.
static int64_t unmap_now(WorkerProcess *self, uint64_t address, uint64_t size) {
    memory_change(self, address, size);
    return windows_munmap(&self->image.memory, &self->image.allocations, address, size);
}

// A thread may unmap the stack it runs on and then end without touching it, as musl's
// __unmapself and bionic's __exit_with_stack_teardown do (munmap, then exit). On Windows the
// thread's next system call is an exception, which Windows delivers on the thread's stack: with
// none there, it ends the whole process, with status 0. So a munmap whose range holds the calling
// thread's stack (the bytes just below its stack pointer, which an exception pushes) is put off until the thread ends (exit_guest_thread), and reports
// success; until then the pages stay mapped, where Linux would fault on them.
static int64_t mem_unmap(KernelTask *task, uint64_t address, uint64_t size) {
    WorkerProcess *self = process_of(task);
    WindowsThread *thread = active;
    if (thread && &thread->guest.task == task && size && !(address & (self->image.memory.page_size - 1)) &&
        thread->call_sp > address && thread->call_sp - address <= size && !thread->unmap_size) {
        thread->unmap_start = address;
        thread->unmap_size = size;
        return 0;
    }
    return unmap_now(self, address, size);
}

static int64_t mem_remap(KernelTask *task, const uint64_t args[6]) {
    WorkerProcess *self = process_of(task);
    memory_change(self, args[0], args[1]);
    return windows_mremap(&self->image.memory, &self->image.allocations, args);
}

// The heap starts where the program, the first image mapped, ends; a fork child and a restored
// process know where.
static uint64_t mem_brk(KernelTask *task, uint64_t address) {
    WorkerProcess *self = process_of(task);
    return windows_brk(&self->image.memory, &self->image.allocations, self->image.brk_start, &self->image.brk,
                       address);
}

static int64_t mem_advise(KernelTask *task, uint64_t address, uint64_t size, uint64_t advice) {
    WorkerProcess *self = process_of(task);
    memory_change(self, address, size);
    return windows_madvise(&self->image.memory, &self->image.allocations, address, size, advice);
}

static int64_t mem_mincore(KernelTask *task, uint64_t address, uint64_t size, uint64_t vector) {
    return windows_mincore(&process_of(task)->image.memory, address, size, vector);
}

// HostMem.map_file: shmat's mapping of a System V segment's file.
static int64_t map_file(KernelTask *task, const GuestFdResource *file, const uint64_t args[6]) {
    return windows_image_map_shared(&process_of(task)->image, file, args);
}

static int64_t task_clone_thread(KernelTask *task, const uint64_t args[6]) {
    (void)task; // the calling thread is `active`
    return clone_thread(args);
}

static int64_t task_futex(KernelTask *task, const uint64_t args[6]) { return futex_guest(process_of(task), args); }

static int64_t task_set_tid_address(KernelTask *task, uint64_t address) {
    if (address && ((address & 3) || !mapped(task->process->memory, address, sizeof(uint32_t), GUEST_WRITE)))
        return -LINUX_EFAULT;
    active->guest.clear_tid = address;
    return 0; // core/ answers with the guest tid
}

static int64_t task_test_handle(KernelTask *task, const uint64_t args[6]) { return test_handle(files_of(task), args); }

static int64_t task_arch_prctl(KernelTask *task, uint64_t code, uint64_t address) {
    (void)task; // the calling thread is `active`
    return engine->arch_prctl ? engine->arch_prctl(active->engine, code, address) : -LINUX_ENOSYS;
}

// The bases of the thread `task` is: the calling thread's, or a tracee's, which waits at its stop
// (core/task/ptrace.c).
static WindowsThread *thread_of(KernelTask *task);
static void task_thread_bases(KernelTask *task, int set, uint64_t bases[2]) {
    if (engine->thread_bases) engine->thread_bases(thread_of(task)->engine, set, bases);
    else if (!set) bases[0] = bases[1] = 0;
}

static const HostMem host_mem = {
    .map = mem_map, .unmap = mem_unmap, .protect = mem_protect, .remap = mem_remap, .advise = mem_advise,
    .mincore = mem_mincore, .sync = mem_sync, .brk = mem_brk, .map_file = map_file,
};
static const HostTask host_task = {
    .clone_thread = task_clone_thread, .fork = fork_process, .execve = exec_guest, .futex = task_futex,
    .set_tid_address = task_set_tid_address, .arch_prctl = task_arch_prctl, .thread_bases = task_thread_bases,
    .usage = windows_usage, .test_handle = task_test_handle, .clone_fs_vfork = 1,
};
static const Host host_system = {.thread = &windows_host_thread, .proc = &windows_host_proc, .mem = &host_mem,
                                 .task = &host_task, .events = &windows_fd_events};

// Clears self->process and sets what makes it this worker's, in place: KernelProcess is over a
// megabyte (core/task/task.h), never built as a value or returned by one on a stack.
static void process_record(WorkerProcess *self) {
    memset(&self->process, 0, sizeof(self->process));
    if (engine) { // the root is made before the engine is known (choose_engine)
        self->process.machine = engine->machine;
        self->process.compat = (uint8_t)kernel_compat_bit(compat32_of(engine->machine));
        self->process.abi = engine->abi;
    }
    self->process.host = &host_system;
    self->process.memory = &self->image.memory;
    self->process.files = &self->kernel_files;
    self->process.sockets = &self->sockets;
}

// A guest process of this host process, empty: the root, which the worker's start fills, or one that
// a fork or a vfork child's execve makes (process_new). Its files and sockets are its own
// descriptors', file state's and memory's; what it has of the engine, equip_process's. NULL without
// memory.
static WorkerProcess *make_process(void) {
    WorkerProcess *self = calloc(1, sizeof(*self));
    if (!self) return NULL;
    process_record(self);
    kernel_locks_init(&self->process.locks);
    self->sockets = (GuestSockets){.memory = &self->image.memory, .files = &self->files,
                                   .kernel_files = &self->kernel_files, .unlock = kernel_block_begin_current,
                                   .lock = kernel_block_end_current};
    self->main_thread.guest.task = (KernelTask){.process = &self->process};
    return self;
}

static int equip_process(WorkerProcess *self) {
    self->process.machine = engine->machine;
    self->process.compat = (uint8_t)kernel_compat_bit(compat32_of(engine->machine));
    self->process.abi = engine->abi;
    return (self->main_thread.engine = engine->thread_new(&self->main_thread)) ? 0 : -LINUX_ENOMEM;
}

// A process make_process made, and its first thread's state unless the thread ran and ended.
static void free_process(WorkerProcess *self) {
    if (self->main_thread.engine) engine->thread_free(self->main_thread.engine);
    free(self);
}

static void dump_shadow_stats_if_enabled(WorkerProcess *self) {
    if (debug_option("shadow-stats") && engine->print_stats) engine->print_stats(self->engine);
}

// Close guest files before the host process exits. The broker publishes the wait status
// together with the final CPU times when the job reports that this process has ended.
typedef struct {
    GuestFileDescription *master;
    HANDLE host_in;
    HANDLE host_out;
    HANDLE in_thread;
    HANDLE out_thread;
    volatile LONG stop;
} WinPtyBridge;

static WinPtyBridge win_pty_bridge;

static void win_pty_drain_output(WinPtyBridge *b) {
    if (!b->master) return;
    const GuestFdResource *r = guest_file_resource(b->master);
    if (!r || !r->ops || !r->ops->read) return;
    unsigned char buf[4096];
    for (;;) {
        int64_t n = r->ops->read(r->metadata, buf, sizeof(buf), KOPEN_NONBLOCK);
        if (n <= 0) break;
        DWORD written = 0;
        if (b->host_out != INVALID_HANDLE_VALUE) WriteFile(b->host_out, buf, (DWORD)n, &written, NULL);
    }
}

static DWORD WINAPI win_pty_out_thread(LPVOID opaque) {
    WinPtyBridge *b = opaque;
    const GuestFdResource *r = guest_file_resource(b->master);
    unsigned last_cols = 0, last_rows = 0, winsz_ticks = 0;
    CONSOLE_SCREEN_BUFFER_INFO csbi;
    if (b->host_out != INVALID_HANDLE_VALUE && GetConsoleScreenBufferInfo(b->host_out, &csbi)) {
        last_cols = (unsigned)(csbi.srWindow.Right - csbi.srWindow.Left + 1);
        last_rows = (unsigned)(csbi.srWindow.Bottom - csbi.srWindow.Top + 1);
    }
    while (!InterlockedCompareExchange(&b->stop, 0, 0)) {
        win_pty_drain_output(b);
        if (r && r->ops && r->ops->poll_mask && (r->ops->poll_mask(r->metadata) & GUEST_EVENT_HUP)) break;
        if (b->host_out != INVALID_HANDLE_VALUE && ++winsz_ticks >= 12) {
            winsz_ticks = 0;
            if (GetConsoleScreenBufferInfo(b->host_out, &csbi)) {
                unsigned cols = (unsigned)(csbi.srWindow.Right - csbi.srWindow.Left + 1);
                unsigned rows = (unsigned)(csbi.srWindow.Bottom - csbi.srWindow.Top + 1);
                if (cols > 0 && rows > 0 && (cols != last_cols || rows != last_rows)) {
                    last_cols = cols;
                    last_rows = rows;
                    (void)kernel_pty_resize(r, cols, rows);
                }
            }
        }
        Sleep(4);
    }
    win_pty_drain_output(b);
    return 0;
}

static DWORD WINAPI win_pty_in_thread(LPVOID opaque) {
    WinPtyBridge *b = opaque;
    const GuestFdResource *r = guest_file_resource(b->master);
    unsigned char buf[1024];
    while (!InterlockedCompareExchange(&b->stop, 0, 0)) {
        DWORD got = 0;
        if (!ReadFile(b->host_in, buf, sizeof(buf), &got, NULL) || got == 0) break;
        size_t off = 0;
        while (off < got && !InterlockedCompareExchange(&b->stop, 0, 0)) {
            int64_t w = r->ops->write(r->metadata, buf + off, got - off, KOPEN_NONBLOCK);
            if (w > 0) off += (size_t)w;
            else if (w == -LINUX_EAGAIN) Sleep(2);
            else return 0;
        }
    }
    return 0;
}

static int win_pty_bridge_attach(GuestFileDescription *master) {
    if (!master) return -LINUX_EINVAL;
    win_pty_bridge.master = master;
    win_pty_bridge.host_in = GetStdHandle(STD_INPUT_HANDLE);
    win_pty_bridge.host_out = GetStdHandle(STD_OUTPUT_HANDLE);
    InterlockedExchange(&win_pty_bridge.stop, 0);
    win_pty_bridge.out_thread = CreateThread(NULL, 0, win_pty_out_thread, &win_pty_bridge, 0, NULL);
    win_pty_bridge.in_thread = CreateThread(NULL, 0, win_pty_in_thread, &win_pty_bridge, 0, NULL);
    if (!win_pty_bridge.out_thread) {
        guest_file_release(master);
        win_pty_bridge.master = NULL;
        return -LINUX_EAGAIN;
    }
    return 0;
}

static int win_pty_bridge_start(KernelTask *task, GuestFdTable *table, unsigned cols, unsigned rows) {
    if (!cols || !rows) {
        CONSOLE_SCREEN_BUFFER_INFO csbi;
        HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
        if (out != INVALID_HANDLE_VALUE && GetConsoleScreenBufferInfo(out, &csbi)) {
            if (!cols) cols = (unsigned)(csbi.srWindow.Right - csbi.srWindow.Left + 1);
            if (!rows) rows = (unsigned)(csbi.srWindow.Bottom - csbi.srWindow.Top + 1);
        }
        if (!cols) cols = 80;
        if (!rows) rows = 24;
    }
    GuestFileDescription *master = NULL;
    int err = kernel_pty_console(task, table, cols, rows, &master);
    if (err) return err;
    return win_pty_bridge_attach(master);
}

static void win_pty_bridge_flush(void) {
    if (!win_pty_bridge.master) return;
    InterlockedExchange(&win_pty_bridge.stop, 1);
    if (win_pty_bridge.out_thread) {
        WaitForSingleObject(win_pty_bridge.out_thread, 500);
        CloseHandle(win_pty_bridge.out_thread);
        win_pty_bridge.out_thread = NULL;
    }
    win_pty_drain_output(&win_pty_bridge);
    guest_file_release(win_pty_bridge.master);
    win_pty_bridge.master = NULL;
}

static _Noreturn void exit_guest_thread(unsigned status);

static _Noreturn void exit_process(KernelTask *task, unsigned status) {
    WorkerProcess *self = worker_process(task->process);
    // Stop every sibling thread synchronously at its safe point before tearing down fds or calling
    // ExitProcess, matching Linux exit_group (fixes LTP exit_group01 sibling-still-running race).
    kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
    if (kernel_signal_stop_others(task, KERNEL_STOP_END) == -LINUX_EINTR) {
        kernel_lock_release(task);
        exit_guest_thread(0);
    }
    kernel_lock_release(task);
    gdb_rsp_on_exit(task->process, (int)(status & 0xff) << 8); // a debugger's session hears of it
    dump_shadow_stats_if_enabled(self);
    kernel_lock_acquire(task, KSYS_LOCK_ALL);
    kernel_ptable_begin_exit(&worker.instance.local.processes, self->process.pid);
    guest_fd_table_close_all(&self->files);
    windows_record_exit_usage(&self->process);
    kernel_lock_release(task);
    win_pty_bridge_flush();
    // What other threads of the worker hold of the instance's table, or are telling others of
    // under it, is let go and sent before the worker goes (core/instance/process_table.h).
    kernel_ptable_exit_begin(&worker.instance.local.processes);
    ExitProcess(status & 0xff);
}

// The calling thread ends; the process with it when it was the last. It leaves the thread list
// (which wakes an execve waiting for it) and the registry together, under the list's locks, which
// also keep guest memory for its tid word. The last thread of a process that ends alone lets go of
// the process once it let go of itself (end_alone_process), and the host process goes on.
static _Noreturn void exit_guest_thread(unsigned status) {
    WindowsThread *thread = active;
    KernelTask *task = &thread->guest.task;
    WorkerProcess *self = worker_process(task->process);
    if (thread->unmap_size) { // its own stack, which it unmapped (mem_unmap): it runs no more guest code
        kernel_lock_acquire(task, KSYS_LOCK_MM_WRITE);
        unmap_now(self, thread->unmap_start, thread->unmap_size);
        kernel_lock_release(task);
        thread->unmap_size = 0;
    }
    int alone = ends_alone(self);
    kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
    task->exit_code = (int32_t)status;
    kernel_task_exit(task); // its robust list first, as Linux's mm_release
    windows_thread_clear_tid(&thread->guest, &self->futex);
    unsigned left = windows_thread_remove(&thread->guest);
    if (left || alone) kernel_task_unlink(task);
    if (!left) self->exit_code = (int)status;
    kernel_lock_release(task);
    if (!left && !alone) exit_process(task, status);
    active = NULL;
    if (thread == &worker.root->main_thread) {
        // The initial guest stack is mapped on this thread until the process ends.
        for (;;) Sleep(INFINITE);
    }
    engine->thread_exit(thread->engine); // the engine's, which lists it no more
    thread->engine = NULL;
    CloseHandle(thread->host); // out of the thread list and the registry: no kick uses it any more
    if (thread != &self->main_thread) free(thread); // a process's first thread is the process's
    if (!left) end_alone_process(self);
    _endthreadex(status);
    abort(); // _endthreadex does not return
}

__attribute__((noreturn)) static void thread_exit(KernelTask *task, int status) {
    (void)task; // the calling thread's (active)
    exit_guest_thread((unsigned)status);
}
__attribute__((noreturn)) static void process_exit(KernelTask *task, int status) { exit_process(task, (unsigned)status); }
__attribute__((noreturn)) static void process_dies(KernelTask *task, int signal) {
    task->process->host->proc->default_action(signal);
    crash(128 + (UINT)signal); // the default action ends the host process
}

// How a guest thread of this worker ends, or its process, between its runs of guest code
// (core/task/guest_thread.h).
static const KernelThreadHost thread_host = {.inprocess = &worker.inprocess,
                                             .thread_exit = thread_exit,
                                             .process_exit = process_exit,
                                             .process_dies = process_dies,
                                             .vfork_end = end_vfork,
                                             .dying = gdb_rsp_on_exit};

static void start_inprocess(WorkerProcess *self);

void windows_guest_syscall(WindowsThread *thread, GuestSyscall *call, uint64_t pc) {
    KernelTask *task = &thread->guest.task;
    guest_vdso_clock_tick(); // the vDSO's clocks kept current, before the call takes any lock
    // core takes the locks of the call's class and returns with them held (core/event/kernel_lock.h). A
    // vfork child's exit holds them all: it ends in the table, and the thread is the parent's again.
    thread->call_sp = engine->call_stack_pointer ? engine->call_stack_pointer(call) : 0;
    GuestSyscallResult result = engine->syscall(task, call);
    if (worker.trace) {
        const char *origin =
            guest_vdso_trap(worker_process(task->process)->image.vdso, engine->machine, pc) ? " [vDSO]" : "";
        fprintf(stderr, "linux syscall %llu(%#llx,%#llx,%#llx,%#llx,%#llx,%#llx) = %lld%s\n",
                (unsigned long long)call->number, (unsigned long long)call->args[0],
                (unsigned long long)call->args[1], (unsigned long long)call->args[2],
                (unsigned long long)call->args[3], (unsigned long long)call->args[4],
                (unsigned long long)call->args[5], (long long)result.value, origin);
    }
    // An execve that changed the process's engine ends in the new program's registers, and the thread
    // goes on in the new engine: what called this is the old one's.
    const int changed = thread->engine_changed;
    thread->engine_changed = 0;
    if (changed) call->regs = (GuestContext *)(void *)thread->exec_regs;
    kernel_thread_syscall_end(&thread_host, task, call, result);
    if (!changed) return;
    start_inprocess(worker_process(task->process));
    engine->thread_resume(thread->engine, call->regs);
    engine->run(thread->engine);
}

// The root and its first thread, as a guest program starts (start_guest) or a fork child
// (windows_run_fork) does: self->process is filled in, and its locks start here, in fine mode
// (core/event/kernel_lock.h). The thread's registers are its caller's to set.
static int open_process(WorkerProcess *self) {
    kernel_locks_init(&self->process.locks);
    if (windows_signals_init(&kernel_block_hooks, start_exec)) return reject("cannot set up signals");
    SetUnhandledExceptionFilter(unhandled_exception);
    active = &self->main_thread;
    windows_threads_start(&active->guest, &self->process);
    kernel_task_link(&active->guest.task);
    windows_instance_receive(&worker.instance, &self->process); // what was sent meanwhile too
    return 0;
}



// The vDSO's clocks, as the engine keeps them, before the first program runs.
static void setup_vdso_clock(void) {
    if (engine->vdso_clock) engine->vdso_clock();
}

// The engine of `self`'s memory, which shares translations with the instance as `share` says.
// 0, or -1 with what refused it in `*why` (or NULL).
static int open_engine(WorkerProcess *self, WindowsGuestShare share, const char **why) {
    *why = NULL;
    self->engine = engine->space_open(&self->process, &worker.instance, share, why);
    return self->engine ? 0 : -1;
}

// `self` ended: its engine drops what it made of it, for the next process to take.
static void close_engine(WorkerProcess *self) {
    if (self->engine) engine->space_close(self->engine);
    self->engine = NULL;
}

// windows_threads_set_kick: a thread to its safe point. The calling thread is in a system call,
// and takes its signals as the call ends.
static void kick_thread(WindowsGuestThread *guest) {
    WindowsThread *thread = (WindowsThread *)((char *)guest - offsetof(WindowsThread, guest));
    if (thread == active) return;
    AcquireSRWLockShared(&engine_kicks);
    if (thread->engine) engine->kick(thread);
    ReleaseSRWLockShared(&engine_kicks);
}

// Starts the root's engine, and, once, what every engine of the host process has (engine->start),
// and the kicks; its first thread, the calling one, can be kicked. 0, or the worker's failure.
static int start_engine(WorkerProcess *self) {
    const char *why;
    if (open_engine(self, worker.share, &why)) {
        // What the engine said, as the Linux and macOS workers say it (host/linux/shadow_x86_64.c).
        char message[256];
        snprintf(message, sizeof(message), "cannot start the engine%s%s", why ? ": " : "", why ? why : "");
        return reject(message);
    }
    if (!worker.started) {
        const char *failure = engine->start(self->engine);
        if (failure) return reject(failure);
        worker.started = 1;
    }
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &active->host,
                         THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION,
                         FALSE, 0))
        return reject("cannot open the guest's first thread");
    windows_threads_set_kick(kick_thread);
    return 0;
}

// Runs the guest on the first thread, from the registers it was given. Never returns.
static int enter_guest(void) { engine->run(active->engine); }

// ---- Snapshots (core/snapshot/snapshot.h, refactor/11-snapshot.md) ----------------------------------------
//
// Taking one: the control channel (host/win32/control.h, `vmia run --name NAME`) asks for it;
// core freezes every guest thread where it reaches the kernel (kernel_snapshot_take: the threads
// park in windows_guest_syscall and windows_guest_safe_point) and writes the snapshot, which goes back to the
// client through the pipe; then the threads go on, or the process ends. Restoring one: `vmia
// restore FILE` continues a process this worker or the Linux worker froze, with its pid and
// tids, and with this worker's standard streams, mounts (`--root HOST_DIR` for a root that was a
// host directory, `--remap`) and CPU in place of the ones it was taken with. Both need the engine
// to steer a thread running guest code to a safe point and to start one at any instruction; its
// registers are the engine's (thread_snapshot, thread_restore), the rest is this file's and
// host/win32/snapshot.h's.

static WindowsThread *thread_of(KernelTask *task) {
    WindowsGuestThread *guest = (WindowsGuestThread *)((char *)task - offsetof(WindowsGuestThread, task));
    return (WindowsThread *)((char *)guest - offsetof(WindowsThread, guest));
}

static void thread_state(void *host, KernelTask *task, KernelSnapshotThread *out) {
    (void)host;
    WindowsThread *thread = thread_of(task);
    engine->thread_snapshot(thread->engine, out); // its TLS and bases: the thread is stopped
    out->clear_child_tid = thread->guest.clear_tid;
}

// WindowsSnapshotProcess.busy: a snapshot holds one guest process, the root, and its host process
// has others beside it.
static const char *snapshot_busy(void) {
    if (!engine->thread_snapshot) return "the guest's engine on this host takes no snapshots yet";
    return worker.multi && kernel_process_set_count(&worker.inprocess_storage.set) > 1
               ? "the instance has another process in its host process"
               : NULL;
}

// The root as its snapshots see it, which a restore fills.
static WindowsSnapshotProcess snapshot_process;

static int win32_extra_save_cb(void *host, SnapshotWriter *out) {
    (void)host;
    if (!worker.gui) return 0;
    KernelSnapshotDevices devs;
    kernel_snapshot_devices_init(&devs);
    KernelSnapshotDevice gui_dev = win32_gui_snapshot_device(worker.gui);
    int err = kernel_snapshot_devices_add(&devs, &gui_dev);
    if (!err) err = kernel_snapshot_devices_save(&devs, out);
    kernel_snapshot_devices_destroy(&devs);
    return err;
}

static int win32_restore_devices_cb(const KernelSnapshotDeviceInbox *inbox, KernelSnapshotRestore *restore) {
    if (!inbox || !inbox->count) return 0;
    if (!worker.gui && kernel_snapshot_device_inbox_has_type(inbox, "display.wayland")) {
        char why[160] = "cannot initialize headless display";
        worker.gui = win32_gui_start("headless", &worker.instance.local.instance, restore->files,
                                     debug_option("wayland") != NULL, why, sizeof(why));
    }
    KernelSnapshotDevices devs;
    kernel_snapshot_devices_init(&devs);
    int err = 0;
    if (worker.gui) {
        KernelSnapshotDevice gui_dev = win32_gui_snapshot_device(worker.gui);
        err = kernel_snapshot_devices_add(&devs, &gui_dev);
    }
    if (!err) {
        err = kernel_snapshot_device_inbox_restore_all(inbox, &devs, restore->files, &restore->objects,
                                                       restore->message, sizeof(restore->message));
    }
    kernel_snapshot_devices_destroy(&devs);
    return err;
}

static const WindowsSnapshotProcess *snapshot_of(WorkerProcess *self) {
    snapshot_process = (WindowsSnapshotProcess){
        .process = &self->process, .files = &self->kernel_files, .image = &self->image,
        .proc = &worker.mounts.table.vfs.proc, .program = &self->program, .cpu = &worker.cpu, .isa = engine->isa ? engine->isa() : NULL,
        .thread_state = thread_state, .busy = snapshot_busy,
        .extra_save = win32_extra_save_cb, .restore_devices = win32_restore_devices_cb};
    return &snapshot_process;
}

// Answers the control channel the launcher handed over (`--name`), once the process runs.
static int start_control(HANDLE pipe) {
    const WindowsSnapshotProcess *process = snapshot_of(worker.root);
    if (windows_snapshot_join(windows_process_table_section(), process, pipe != INVALID_HANDLE_VALUE))
        return reject("cannot join the session checkpoint coordinator");
    if (pipe == INVALID_HANDLE_VALUE) return 0;
    if (windows_snapshot_control(pipe, process, spawn_outside)) return reject("cannot start the control channel");
    return 0;
}

// The threads of the process being restored, main_thread first, each with the registers its
// snapshot recorded until the engine runs and it can take them (restore_guest).
static KernelSnapshotRestoredThreads restoring;

// KernelSnapshotRestore.thread: a thread of the registry with the snapshot's tid, not running.
static int restore_thread(KernelSnapshotRestore *restore, const KernelSnapshotThreadRecord *record, KernelTask **task) {
    (void)restore;
    uint64_t tls_limit = worker.root->process.abi->task_size;
    if (record->tls >= tls_limit || record->gs_base >= tls_limit) return -LINUX_EINVAL;
    int first = !restoring.count;
    WindowsThread *thread = first ? &worker.root->main_thread : new_thread();
    if (!thread) return -LINUX_ENOMEM;
    if (!first && !(thread->ready = CreateEventW(NULL, FALSE, FALSE, NULL))) {
        free_thread(thread);
        return -LINUX_ENOMEM;
    }
    if (kernel_snapshot_threads_add(&restoring, thread, record)) {
        if (!first) {
            CloseHandle(thread->ready);
            free_thread(thread);
        }
        return -LINUX_ENOMEM;
    }
    if (first) {
        windows_threads_start(&thread->guest, &worker.root->process);
        thread->guest.tid = record->tid; // the process's first thread may have ended before
    } else {
        windows_thread_add(&thread->guest, &worker.root->main_thread.guest, record->tid,
                           KERNEL_CLONE_FS | KERNEL_CLONE_FILES);
    }
    engine->set_tls(thread->engine, record->tls);
    thread->snapshot_staged = 1;
    thread->guest.clear_tid = record->clear_child_tid;
    *task = &thread->guest.task;
    return 0;
}

// The ports the host may reach the guest's sockets at (-p), as docker -p takes them, in the
// instance's loopback table (core/net/loopback.h), which its every process shares. NULL, or what
// is wrong.
static const char *publish_ports(const WindowsWorkerOptions *options) {
    Instance *instance = &worker.instance.local.instance;
    for (size_t index = 0; index < options->start.publish.count; ++index) {
        KernelLoopbackName name;
        if (kernel_loopback_parse_publish(options->start.publish.items[index], &name) ||
            instance->loopback(instance, KERNEL_LOOPBACK_PUBLISH, &name, &name))
            return "-p must be [ADDRESS:]HOST_PORT:GUEST_PORT[/tcp|/udp], with each guest port once";
    }
    return NULL;
}

// Continues the process the snapshot `options->snapshot` holds. Returns only if it cannot.
// --gui: the display (display/gui_win32.h), once the process is the instance's: the instance's
// screen (core/instance/screen.h) and the compositor's socket are the instance's, before the guest
// runs. NULL, or what is wrong.
static const char *start_display(WorkerProcess *self, const WindowsWorkerOptions *options) {
    static char why[160];
    if (!options->start.gui) return NULL;
    snprintf(why, sizeof(why), "cannot initialize display");
    worker.gui = win32_gui_start(options->start.gui, &worker.instance.local.instance, &self->kernel_files,
                                 debug_option("wayland") != NULL, why, sizeof(why));
    return worker.gui ? NULL : why;
}

static int restore_guest(WorkerProcess *self, const WindowsWorkerOptions *options) {
    process_record(self);
    // The process table comes from the snapshot: the process keeps its pid, its threads their tids.
    const WindowsInstanceMember member = {
        .process = &self->process, .memory = &self->image.memory, .futex = &self->futex,
        .futex_words = &self->futex_words, .mounts = &worker.mounts, .files = &self->kernel_files};
    if (windows_instance_open(&worker.instance, options->instance, options->broker, &member, &kernel_block_hooks))
        return reject("cannot set up the process's instance");
    const char *display = start_display(self, options);
    if (display) return reject(display);
    // A snapshot keeps no published ports: the restore publishes what its command line names.
    const char *ports = publish_ports(options);
    if (ports) return reject(ports);
    const WindowsSnapshotProcess *process = snapshot_of(self);
    if (windows_snapshot_join(options->instance, process, options->control != INVALID_HANDLE_VALUE))
        return reject("cannot join the session checkpoint coordinator");
    kernel_locks_init(&self->process.locks);
    if (windows_signals_init(&kernel_block_hooks, start_exec)) return reject("cannot set up signals");
    char message[320];
    GuestIsaPolicy isa;
    setup_vdso_clock(); // the restore keeps the snapshot's page again (core/snapshot/snapshot.c)
    const char *failure = windows_snapshot_restore_member(options->snapshot, options->start.restore_url,
                                                          options->start.restore_lazy, options->snapshot_index, process,
                                                          options->start.remap, engine->translator, restore_thread,
                                                          &restoring, &isa, message, sizeof(message));
    if (failure) return reject(failure);
    {
        GuestFileDescription *restored_pty = NULL;
        if (!kernel_pty_attach_console(&worker.instance.local.instance, &self->files, &restored_pty) && restored_pty)
            (void)win_pty_bridge_attach(restored_pty);
    }
    engine->set_cpu(&worker.cpu, &isa);
    show_cpu();
    WindowsThread *main_thread = &self->main_thread;
    active = main_thread;
    int error = start_engine(self);
    if (error) return error;
    // Each thread takes its registers, now that the engine knows the CPU's vector state.
    for (size_t index = 0; index < restoring.count; ++index) {
        WindowsThread *thread = restoring.threads[index].thread;
        if (engine->thread_restore(self->engine, thread->engine, &restoring.threads[index]))
            return reject("cannot restore the snapshot: a thread's registers do not fit this CPU");
    }
    KernelProcessTable *table = &worker.instance.local.processes;
    int32_t host = (int32_t)GetCurrentProcessId();
    kernel_ptable_set_host(table, self->process.pid, host, self->process.pid);
    kernel_task_link(&main_thread->guest.task);
    if (main_thread->guest.tid != (uint32_t)self->process.pid)
        kernel_ptable_set_host(table, (int32_t)main_thread->guest.tid, host, main_thread->guest.tid);
    for (size_t index = 1; index < restoring.count; ++index) {
        WindowsThread *thread = restoring.threads[index].thread;
        HANDLE ready = thread->ready;
        uintptr_t native = _beginthreadex(NULL, 0, enter_child, thread, 0, NULL);
        if (!native) return reject("cannot start a thread of the snapshot");
        __atomic_store_n(&thread->host, (HANDLE)native, __ATOMIC_RELEASE); // closed as the thread exits
        kernel_task_link(&thread->guest.task);
        kernel_ptable_set_host(table, (int32_t)thread->guest.tid, host, thread->guest.tid);
        if (!SetEvent(ready)) return reject("cannot start a thread of the snapshot");
    }
    // Its threads are in place: what other processes send it reaches it, and what they sent before.
    windows_instance_receive(&worker.instance, &self->process);
    kernel_snapshot_threads_release(&restoring);
    if ((error = start_control(options->control))) return error;
    error = windows_snapshot_ready(options->snapshot_index);
    if (!options->snapshot_index) kernel_snapshot_finish_session_tmpfs(&self->kernel_files);
    if (error) return reject("session restore was aborted");
    windows_worker_ready(options->ready);
    return enter_guest();
}

// Builds `program`, prepared, in `image`, which holds nothing yet: the guest's stack, and the
// program's image on it. The stack is memory of its own, which a fork child can have at the same
// address: the Windows thread's stack is where the child's own thread stack is. It is the first
// guest memory, which the layout (core/mm/mm.h) puts at the top of the arena. 0 or a negative errno.
static int build_program(const WindowsLoader *load, KernelProgram *program, WindowsImage *image,
                         GuestAddress *entry, GuestAddress *sp) {
    GuestMemory *memory = &image->memory;
    unsigned char *guest_stack =
        windows_guest_alloc(memory, 0, GUEST_STACK_BYTES, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!guest_stack) return -LINUX_ENOMEM;
    memory->stack = (GuestRegion){.start = {(uintptr_t)guest_stack}, .size = GUEST_STACK_BYTES, .permissions = GUEST_READ | GUEST_WRITE};
    // A guest address: in a guest window guest_memory_data has the host's.
    return windows_image_build(load, program, image, guest_memory_data(memory, (uintptr_t)guest_stack), entry, sp);
}

// The engine of the process's first program, of `machine`, where the worker started before it knew
// the program (start_record, start_outside: in its parent's engine): the process changes to it before
// any of its memory is there and before its engine is open. 0 or a negative errno.
static int choose_first_engine(WorkerProcess *self, GuestMachine machine) {
    const WindowsGuestEngine *next = engine_for(machine);
    if (next == engine) return 0;
    GuestCpuModel cpu;
    if (!next || next_cpu(next, &cpu)) return -LINUX_ENOEXEC;
    close_window(&self->image, &self->window);
    worker.window = *window_setting(next);
    engine->thread_free(self->main_thread.engine);
    use_engine(next);
    worker.cpu = cpu;
    worker.fork_host = 0;
    show_cpu();
    const char *failure = engine->window_start ? engine->window_start() : NULL;
    if (failure || kernel_signal_set_cpu(&self->process, &worker.cpu)) return -LINUX_ENOEXEC;
    return equip_process(self);
}

// Builds self->program, prepared, as the process's first program, in the window its machine takes
// (a vfork child's was opened as its parent's: process_new). 0 or a negative errno.
static int build_first_program(WorkerProcess *self, GuestAddress *entry, GuestAddress *sp) {
    const GuestMachine machine = self->program.image.machine;
    int chosen = choose_first_engine(self, machine);
    if (chosen) return chosen;
    if (own_windows(engine) && (!self->window || self->image.machine != machine)) {
        close_window(&self->image, &self->window);
        const char *failure = open_image(engine, &self->image, &self->window, program_abi(machine));
        if (failure) {
            fprintf(stderr, "vmia: %s\n", failure);
            return -LINUX_ENOMEM;
        }
    }
    int error = build_program(&loader, &self->program, &self->image, entry, sp);
    if (!error) program_installed(self);
    return error;
}

// Several guest processes in this host process (worker.multi): with a guest window and an engine
// that forks a thread into another address space, unless --debug window-fork=host asks for the
// host's fork, the root is the first of them, and a default action ends any other alone.
static void start_inprocess(WorkerProcess *self) {
    worker.multi = self->image.memory.window && !worker.fork_host && engine->space_fork && engine->thread_fork;
    if (!worker.multi) return;
    kernel_inprocess_init(&worker.inprocess_storage, &self->process, &inprocess_ops, NULL,
                          (int64_t)GetCurrentProcessId());
    worker.inprocess = &worker.inprocess_storage;
    windows_signals_set_end_alone(end_alone_signal);
    // The relay hands each process of the host process what the table queued for it.
    kernel_wake_set_receiver(&worker.instance.local.wake, kernel_process_set_relay, &worker.inprocess_storage.set);
}

// Runs the root's first thread from the program's entry, once the process is open (open_process).
// Returns only if it cannot.
static int run_first_program(WorkerProcess *self, GuestAddress entry, GuestAddress sp, HANDLE control) {
    setup_vdso_clock();
    keep_vdso_clock(self);
    int error = start_engine(self);
    if (!error) error = start_control(control);
    if (error) return error;
    start_inprocess(self);
    set_entry_state(self, active, entry, sp);
    // The program looks at what it is to take before its first instruction, as Linux's return to
    // user mode does: its tracer's stop (kernel_ptrace_program_started), signals sent meanwhile.
    if (engine->first_safe_point && kernel_signal_deliverable(&active->guest.task))
        engine->first_safe_point(active->engine);
    return enter_guest();
}

// Runs self->program, prepared, as the first program of the first process of the instance
// `options` name. Returns only if it cannot.
static int start_guest(WorkerProcess *self, const WindowsWorkerOptions *options) {
    GuestAddress entry, sp;
    process_record(self);
    if (kernel_signal_set_cpu(&self->process, &worker.cpu)) return reject("the guest's CPU has no signal frame layout");
    // The instance first: its processes share the program's image (core/task/image.h), and the
    // translations of its code, in banks this process makes (shared_banks).
    if (join_instance(self, options->instance, options->broker, 0)) return reject("cannot set up the process's instance");
    const char *display = start_display(self, options);
    if (display) return reject(display);
    const char *ports = publish_ports(options); // before the program, and so before any fork
    if (ports) return reject(ports);
    worker.share = WINDOWS_GUEST_SHARE_CREATE;
    int error = build_first_program(self, &entry, &sp);
    if (error == -LINUX_ENOMEM) {
        if (!self->image.memory.stack.size) return reject("cannot allocate the guest stack");
        if (self->program.image.fixed)
            return reject("cannot allocate the fixed-address ELF image; try a PIE build");
        return reject("cannot allocate memory for the program's ELF image");
    }
    if (error == -LINUX_E2BIG) return reject("guest arguments exceed stack capacity");
    if (error) return reject("cannot load the program into the guest");
    if ((error = open_process(self))) return error;
    windows_worker_ready(options->ready);
    return run_first_program(self, entry, sp, options->control);
}

// A clean worker that HostProc.start_exec started: the vfork child of the exec record, which this
// process is, runs the record's program as its first. Past the point of no return, a failure ends
// it with SIGSEGV, as Linux's execve. Returns only if it cannot start.
static int start_record(WorkerProcess *self, WindowsSnapshotView *view) {
    size_t size;
    const ForkProcess *process = windows_snapshot_find(view, PART_PROCESS, &size);
    if (!process || size != sizeof(*process)) return reject("exec record without its process");
    const char *failure = restore_worker(self, view, process);
    if (failure) return reject(failure);
    int error = open_process(self);
    if (error) return error;
    KernelTask *task = &active->guest.task;
    size_t handle_count;
    const int64_t *handles = handoff_handles(view, &handle_count);
    const void *record = windows_snapshot_find(view, PART_HANDOFF, &size);
    KernelHandoffFiles transport = socket_handoff(view);
    error = record ? kernel_exec_record_adopt(record, size, task, &self->kernel_files, &transport, handles,
                                              handle_count, &self->program.exec)
                   : -LINUX_EINVAL;
    kernel_files_after_fork(&self->kernel_files, 1);
    if (!error) error = kernel_program_prepare(&self->kernel_files, kernel_program_machine(&self->process, &self->program.exec),
                                               &self->program);
    GuestAddress entry, sp;
    kernel_current = task; // the credentials and AT_SECURE the auxiliary vector shows
    if (!error) error = build_first_program(self, &entry, &sp);
    kernel_current = NULL;
    if (error) crash(windows_signal_exit_code(KERNEL_SIGSEGV));
    kernel_program_show(&worker.mounts.table.vfs, &self->program);
    windows_snapshot_close(view);
    return run_first_program(self, entry, sp, INVALID_HANDLE_VALUE);
}

// A clean worker that vmia exec started (spawn_outside): guest process process->pid, which has no
// parent in the instance, runs the request's program as its first, with its standard handles, the
// client's, as descriptors 0, 1 and 2; the request's credentials, directory and program are core's
// to take (kernel_process_enter_outside). What stops it from running the program it says on its
// standard error, the client's, and it ends with status 125, as a first process does. Returns only
// if it cannot start.
static int start_outside(WorkerProcess *self, WindowsSnapshotView *view) {
    size_t size;
    const ForkProcess *process = windows_snapshot_find(view, PART_PROCESS, &size);
    if (!process || size != sizeof(*process)) return reject("exec request without its process");
    const char *failure = restore_worker(self, view, process);
    if (failure) return reject(failure);
    int error = open_process(self);
    if (error) return error;
    KernelTask *task = &active->guest.task;
    const void *request = windows_snapshot_find(view, PART_REQUEST, &size);
    ControlExec exec;
    if (!request || kernel_control_exec_decode(request, size, &exec)) return reject("the request is not one");
    if (exec.tty) {
        if (win_pty_bridge_start(task, &self->files, exec.tty_cols, exec.tty_rows))
            return reject("cannot allocate the exec pseudo-terminal");
    } else if (windows_files_install_standard(&self->files, &kernel_block_hooks)) {
        return reject("cannot install the standard streams");
    }
    kernel_files_after_fork(&self->kernel_files, 1);
    char what[KERNEL_PATH_MAX + 16];
    error = kernel_process_enter_outside(task, &self->kernel_files, &exec, &self->program.exec, what, sizeof(what));
    if (!error) snprintf(what, sizeof(what), "cannot run %s", exec.argv[0]);
    GuestAddress entry, sp;
    kernel_current = task; // the credentials that prepare the program, and AT_SECURE with them
    if (!error) error = kernel_program_prepare(&self->kernel_files, kernel_program_machine(&self->process, &self->program.exec),
                                               &self->program);
    if (!error) error = build_first_program(self, &entry, &sp);
    kernel_current = NULL;
    kernel_control_exec_free(&exec);
    if (error) {
        char words[48];
        fprintf(stderr, "vmia: %s: %s\n", what, windows_image_open_failure(error, words));
        return 125;
    }
    kernel_process_show(&self->process, &self->program.exec);
    kernel_task_name_after(task, &self->program.exec);
    kernel_program_show(&worker.mounts.table.vfs, &self->program);
    windows_snapshot_close(view);
    return run_first_program(self, entry, sp, INVALID_HANDLE_VALUE);
}

// The guest process this host process runs, empty: what the worker's start fills.
static WorkerProcess *new_root(void) {
    WorkerProcess *self = make_process();
    if (!self) {
        fputs("vmia: cannot allocate the guest process\n", stderr);
        ExitProcess(125);
    }
    worker.root = self;
    return self;
}

int windows_run_fork(HANDLE section) {
    int error = start_worker();
    if (error) return error;
    WorkerProcess *self = new_root();
    WindowsSnapshotView view;
    (void)gdb_rsp_fork_child(); // a debugger's session stays with the parent (follow-fork child entry stop: x86-64 only)
    if (windows_snapshot_open(section, &view)) return reject("invalid fork snapshot");
    worker.share = WINDOWS_GUEST_SHARE_JOIN; // the instance's banks, where its first process made them
    // The parent's switches, before anything reads one.
    size_t process_size;
    const ForkProcess *settings = windows_snapshot_find(&view, PART_PROCESS, &process_size);
    if (!settings || process_size != sizeof(*settings)) return reject("fork snapshot without its process");
    // The parent's engine, whose settings the record has: this one runs the parent's program, or one
    // of its own, which may ask for another (choose_first_engine).
    if (settings->engine >= sizeof(engines) / sizeof(engines[0])) return reject("fork snapshot of an unknown engine");
    use_engine(engines[settings->engine]);
    if (equip_process(self)) return reject("cannot allocate the guest's first thread");
    if (set_debug_options(settings->debug, sizeof(settings->debug), settings->debug_count))
        return reject("fork snapshot with malformed debugging switches");
    // The parent's ABI, and its guest window, which its switches name, before the child's memory
    // (host/win32/window_memory.h).
    const char *window_failure = start_window(self);
    if (window_failure) return reject(window_failure);
    kernel_futex_init(&self->futex);
    const ForkThread *thread;
    size_t size;
    if (windows_snapshot_find(&view, PART_REQUEST, &size))
        return start_outside(self, &view);
    if (!windows_snapshot_find(&view, PART_THREAD, &size)) return start_record(self, &view);
    const char *failure = restore_fork(self, &view, &thread);
    if (failure) return reject(failure);
    error = open_process(self);
    if (error) return error;
    setup_vdso_clock();
    keep_vdso_clock(self); // the parent's page, on: the keeper continues from its parameters
    KernelTask *task = &active->guest.task;
    task->signal_mask = thread->signal_mask;
    task->altstack = thread->altstack;
    active->guest.clear_tid = thread->clear_tid;
    // CLONE_CHILD_SETTID, in the child's own memory.
    GuestMemory *memory = &self->image.memory;
    if (thread->set_tid && mapped(memory, thread->set_tid, sizeof(uint32_t), GUEST_WRITE))
        __atomic_store_n((uint32_t *)guest_memory_data(memory, thread->set_tid), (uint32_t)self->process.pid,
                         __ATOMIC_RELEASE);
    if ((error = start_engine(self))) return error;
    if (!engine->fork_thread_load || engine->fork_thread_load(self->engine, active->engine, thread->engine))
        return reject("fork snapshot with a thread this engine cannot take");
    windows_snapshot_close(&view);
    if ((error = start_control(INVALID_HANDLE_VALUE))) return error;
    if (engine->first_safe_point && kernel_signal_deliverable(&active->guest.task))
        engine->first_safe_point(active->engine);
    return enter_guest();
}

int windows_run_worker(const WindowsWorkerOptions *options) {
    int restoring = options->snapshot != INVALID_HANDLE_VALUE;
    if (!restoring && !options->start.argv.count) return reject("worker requires a guest program");
    if (options->instance == INVALID_HANDLE_VALUE || !options->broker) return reject("worker requires its instance");
#ifdef ELF_RUNTIME_ENGINE_TEST
    SetErrorMode(SEM_NOGPFAULTERRORBOX | SEM_FAILCRITICALERRORS);
#endif
    int error = start_worker();
    if (error) return error;
    WorkerProcess *self = new_root();
    // The switches first: everything after may read one.
    char switches[DEBUG_BYTES];
    size_t used = 0;
    for (size_t index = 0; index < options->start.debug.count; ++index) {
        size_t length = strlen(options->start.debug.items[index]) + 1;
        if (length > sizeof(switches) - used) return reject("too many debugging switches");
        memcpy(switches + used, options->start.debug.items[index], length);
        used += length;
    }
    if (set_debug_options(switches, used, (uint32_t)options->start.debug.count)) return reject("unknown debugging switch");
    linux_trace_set_mask(linux_trace_parse(options->start.trace));
    // The instance's identity, which its process table keeps for the processes it starts.
    if (kernel_identity_setup(options->start.user, options->start.allow_setuid ? "1" : NULL))
        return reject("--user takes UID or UID:GID");
    const char *setting_error = windows_instance_configure(&worker.instance, options->start.egress, options->start.dns);
    if (setting_error) return reject(setting_error);
    // A snapshot's guest machine is in its header; a first program's, in its ELF header, which its
    // file shows once the file systems are there: until then they are of the host's own machine's
    // guest, which most programs are.
    GuestMachine machine = engines[0]->machine;
    if (restoring && windows_snapshot_machine(options->snapshot, options->start.restore_url,
                                              options->snapshot_index, &machine))
        return reject("cannot read the snapshot");
    if (restoring && (choose_engine(self, machine) || !engine->thread_restore)) return reject("the snapshot is of a guest architecture this host cannot run");
    kernel_futex_init(&self->futex);
    const char *failure = windows_mounts_from_options(&worker.mounts, options);
    open_descriptor_table(self);
    if (!failure) failure = mount_file_systems(self, machine);
    if (failure) return reject(failure);
    if (options->start.gpu) {
        char why[160] = "cannot initialize GPU";
        Win32Gles *gles = win32_gles_start(why, sizeof(why));
        if (!gles) return reject(why);
        worker.instance.local.instance.gpu = kernel_gpu_new(win32_gles_gpu(gles));
        if (!worker.instance.local.instance.gpu) return reject("cannot initialize virtio-gpu");
    }
    if (options->start.audio) {
        char why[160] = "cannot initialize audio";
        Win32Audio *audio = win32_audio_start(why, sizeof(why));
        if (!audio) return reject(why);
        worker.instance.local.instance.audio = kernel_audio_new(win32_audio_host(audio));
        if (!worker.instance.local.instance.audio) return reject("cannot initialize /dev/dsp");
    }
    if (!restoring) {
        if (options->start.tty) {
            if (win_pty_bridge_start(&self->main_thread.guest.task, &self->files, options->start.tty_cols,
                                     options->start.tty_rows))
                return reject("cannot allocate the pseudo-terminal");
        } else if (windows_files_install_standard(&self->files, &kernel_block_hooks)) {
            return reject("cannot duplicate worker standard streams");
        }
        error = windows_image_find_program(options, &self->kernel_files, &self->program);
        if (!error) error = choose_program_engine(self, &self->program, &machine);
        if (error) {
            char words[48];
            fprintf(stderr, "vmia: cannot run %s: %s\n", options->start.argv.items[0],
                    windows_image_open_failure(error, words));
            return 125;
        }
    }
    // The engine is the guest's now: its settings, the guest's page size, and the window
    // (--debug window, host/win32/window_memory.h, or the engine's own) before any of the
    // guest's memory is mapped. A restored process keeps the host's fork.
    setting_error = configure_engine(options);
    if (!setting_error) setting_error = start_window(self);
    if (setting_error) return reject(setting_error);
    if (restoring) {
        worker.fork_host = 1;
        return restore_guest(self, options); // the snapshot has the descriptors, the standard streams among them
    }
    error = kernel_program_prepare(&self->kernel_files, machine, &self->program);
    if (error) {
        char words[48];
        fprintf(stderr, "vmia: cannot run %s: %s\n", options->start.argv.items[0], windows_image_open_failure(error, words));
        return 125;
    }
    kernel_program_show(&worker.mounts.table.vfs, &self->program);
    return start_guest(self, options);
}


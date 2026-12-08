#include "../host/win32/worker.h"
#include "../core/instance/launch.h"
#include "../host/win32/memory.h"
#include "../host/win32/window_memory.h"
#include "../host/win32/broker.h"
#include "../host/win32/fd_events.h"
#include "../host/win32/children.h"
#include "../host/win32/snapshot.h"
#include "../host/win32/fork.h"
#include "../host/win32/host_file.h"
#include "../host/win32/image.h"
#include "../host/win32/instance.h"
#include "../host/win32/mounts.h"
#include "../host/win32/signals.h"
#include "../host/win32/socket_handoff.h"
#include "../host/win32/threads.h"
#include "../host/win32/win_hal.h"
#include "../host/win32/usage.h"
#include "../abi/cpu_model.h"
#include "../abi/guest_abi.h"
#include "../abi/x86_64/context.h"
#include "../core/abi_wire.h"
#include "core/task/image.h"
#include "core/task/inprocess.h"
#include "core/task/clock.h"
#include "core/task/cred.h"
#include "core/task/sys_cred.h"
#include "core/event/epoll.h"
#include "core/task/exec_record.h"
#include "../core/errno_map.h"
#include "core/task/exec_hooks.h"
#include "core/fd/file_io.h"
#include "core/event/futex.h"
#include "../core/guest.h"
#include "core/instance/instance.h"
#include "core/mm/mm.h"
#include "core/task/program.h"
#include "core/task/signal.h"
#include "core/fd/sys_file.h"
#include "core/task/sys_process.h"
#include "core/task/sys_task.h"
#include "core/task/seccomp.h"
#include "core/task/sys_signal.h"
#include "core/task/signalfd.h"
#include "core/snapshot/snapshot.h"
#include "core/task/task.h"
#include "core/task/vdso.h"
#include "core/task/vfork.h"
#include "../core/fs/builtin.h"
#include "core/net/loopback.h"
#include "core/net/socket.h"
#include "../core/net/unix_socket.h"

#include <bcrypt.h>
#include <process.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../engine/shadow/x86_64.h"

enum {
    GUEST_STACK_BYTES = MM_STACK_BYTES, // in the arena, where core/mm/mm.h's layout puts it
    DISPATCH_STACK_BYTES = 1 << 16,
};

typedef struct WindowsThread {
    _Alignas(16) X86ThreadState shadow;
    // The Windows thread handle, set once it exists and closed on exit.
    HANDLE host;
    WindowsGuestThread guest;
    uint64_t fs_base;
    HANDLE ready;
    int snapshot_staged;
    // The first thread of a guest process this host process started for another's fork or a vfork
    // child's execve (refactor/22-single-process.md, section 15), which waits for the process's locks
    // before it runs guest code; `at_program`: it starts at the entry its program's load left.
    int first_of_process, at_program;
    GuestAddress entry, sp;
} WindowsThread;

static _Thread_local WindowsThread *active;

struct WindowsEngine;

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
    WindowsWindow window; // the guest window image.memory is in, when there is one
    struct WindowsEngine *engine; // the engine of image.memory
    GuestFdTable files;
    KernelFiles kernel_files; // the mount table, working directory and umask over `files`
    KernelProgram program; // the program that runs now: /proc/self shows the root's
    KernelFutexTable futex;
    KernelFutexWords futex_words; // PI futexes and robust lists: core/'s, waiting in `futex`
    // What its calls use (descriptors, file state, the worker's operations) and its sockets; a vfork
    // child has its own copies (core/task/vfork.h).
    GuestHost host;
    GuestSockets sockets;
    WindowsThread main_thread;
    int exit_code; // as its last thread's exit gave it, for a process that ends alone
} WorkerProcess;

// The guest process whose memory `process` runs in: its own, or a vfork child's parent's, which the
// child shares (core/task/vfork.h).
static WorkerProcess *worker_process(const KernelProcess *process) {
    return (WorkerProcess *)((char *)process->memory - offsetof(WorkerProcess, image.memory));
}

// The engine of one guest address space, and the process it serves: the context of its X86ShadowHost.
// The engines of processes that ended are kept, closed, for the next process to take (open_engine).
typedef struct WindowsEngine {
    X86ShadowSpace *shadow;
    WorkerProcess *process; // NULL while closed
    int closing; // its process ended: no new pass uses it (use_engine)
    unsigned using; // passes of the diverter and fault handlers in it (close_engine waits for them)
    int closed; // x86_shadow_close is done: open_engine may hand it out
    struct WindowsEngine *next;
} WindowsEngine;

// A host file the worker was handed for a guest path (--interp, --exec): mounted there by itself
// (core/fs/filemount.h). A sandboxed worker cannot open host paths, only use the handles it gets.

static struct {
    WorkerProcess *root; // the guest process this host process was started for
    WindowsInstance instance; // the process's instance (host/win32/instance.h)
    WindowsMounts mounts; // what the guest's file systems are made of; a fork child inherits it
    int trace;
    // Whether the process shares translations with the instance's other processes (shared_banks):
    // the instance's first makes the banks, its fork children and execve's new workers join them,
    // and a restored process does neither.
    enum { WORKER_SHARE_NONE, WORKER_SHARE_CREATE, WORKER_SHARE_JOIN } share;
    GuestCpuModel cpu; // what the guest is shown of its CPU (configure_engine)
    // The engine's instruction policy (configure_engine), which shows the guest `cpu` and holds it
    // to its instruction set.
    X86InsnPolicy policy;
    // The engines this host process opened, in the order it did (the diverter and the exception
    // handler walk them; a new one goes at the end, which they read without the lock), and the lock
    // under which a closed one is handed out again.
    WindowsEngine *engines;
    SRWLOCK engines_lock;
    // --debug window (start_window; core/instance/window_setting.h): the setting every guest window
    // of the worker is opened with, which its fork children read from the switches they inherit.
    WindowSetting window;
    // With a guest window, a fork or a vfork child's execve makes a guest process in this host
    // process (`multi`), each in a window of its own, all of them in `inprocess.set`; --debug
    // window-fork=host (`fork_host`) keeps the host's fork, for comparison.
    int fork_host, multi;
    KernelInprocess inprocess_storage;
    KernelInprocess *inprocess; // &inprocess_storage with `multi`, else NULL
} worker = {.engines_lock = SRWLOCK_INIT};

// The debugging switches (core/util/debug_options.h): the engine's, the host's, the guest window's
// (core/instance/window_setting.h) and this file's.
static const DebugOptionInfo worker_debug_options[] = {
    {"shadow-stats", NULL, "print the engine's counters when a process ends"},
    {"shadow-trace", NULL, "report what the engine translates"},
    {"shadow-no-share", NULL, "the instance's processes share no translations"},
    {"window-variant", "slot|reg", "with a guest window: how translated code finds its base"},
    {NULL, NULL, NULL},
};
const DebugOptionInfo *const instance_debug_options[] = {
    x86_shadow_debug_options, windows_memory_debug_options, window_debug_options, worker_debug_options, NULL,
};
static const char *const sandboxes[] = {"appcontainer", "none", NULL};
const RunHost instance_host = {
    .platform = "linux/amd64", .sandboxes = sandboxes,
    .empty_root = true, .pack_root = true, .detach = true, .audio = true, .serial = true, .exec = true,
    .snapshot = true, .publish = true,
};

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
static _Noreturn void crash(UINT code) {
    kernel_process_robust_exit(&worker.root->process);
    ExitProcess(code);
}

// A host exception that no handler took: the worker crashes, and walks its robust lists.
static LONG WINAPI unhandled_exception(EXCEPTION_POINTERS *exception) {
    (void)exception;
    kernel_process_robust_exit(&worker.root->process);
    return EXCEPTION_CONTINUE_SEARCH;
}

// How this worker loads programs (host/win32/image.h). The engine translates every guest page and
// recognizes syscall itself.
static const WindowsLoader loader = {
    .machine = GUEST_X86_64,
    .cpu = &worker.cpu,
    .vdso_trap = GUEST_VDSO_X86_SYSCALL,
    .instance = &worker.instance.local.instance,
};

// Whether [address, address + size) of `memory` is mapped with `permissions`.
static int mapped(const GuestMemory *memory, uint64_t address, size_t size, unsigned permissions) {
    return guest_memory_prefix(memory, (GuestAddress){address}, size, permissions) == size;
}

// The process's locks are core's (KernelProcess.locks, fine mode): the dispatcher takes the ones
// each system call's class names, and everything that sleeps lets go of exactly those
// (kernel_block_hooks, kernel_block_begin_current). A process's sockets (WorkerProcess.sockets) are
// its memory's and descriptors'.

static KernelHandoffFiles socket_handoff(const WindowsSnapshotView *view);

// A vfork child (core/task/vfork.h, start_vfork) runs on the thread that called vfork, as a process of
// its own, with a descriptor table and file state of its own; the WorkerProcess's own (process,
// files, kernel_files) stay the parent's, whose other threads go on meanwhile.
typedef struct {
    KernelVforkChild child; // first: what core/task/vfork.h hands back is this
    uint64_t fs_base, clear_tid; // the parent thread's own, which it gets back (finish_vfork)
} WindowsVfork;

// What the calls of the process `task` runs for use: its descriptors, file state and sockets.
static const GuestHost *host_of(const KernelTask *task) {
    return kernel_vfork_host(task->process, &worker_process(task->process)->host);
}
static GuestFdTable *files_of(const KernelTask *task) { return host_of(task)->files; }
static KernelFiles *kernel_files_of(const KernelTask *task) { return host_of(task)->kernel_files; }
static const GuestSockets *sockets_of(const KernelTask *task) {
    return kernel_vfork_sockets(task->process, &worker_process(task->process)->sockets);
}

// The process the thread that calls runs for (a guest thread's: `active`).
static WorkerProcess *active_process(void) { return worker_process(active->guest.task.process); }

// The kernel task whose system calls the engine may answer itself (X86ThreadState.task): none while
// every call is traced (handle_syscall).
static KernelTask *engine_task(WindowsThread *thread) { return worker.trace ? NULL : &thread->guest.task; }

// The thread of `state`, `thread`, starts at the program's entry in `self`'s engine.
static void set_entry_state(WorkerProcess *self, WindowsThread *thread, GuestAddress entry, GuestAddress sp) {
    X86ThreadState *state = &thread->shadow;
    x86_shadow_thread_init(self->engine->shadow, state, state->dispatch_sp, entry.value, sp.value);
    state->task = engine_task(thread);
}

// The Win32 side of the shadow engine (engine/shadow/x86_64.h). The TEB is the thread block.
//
// A code bank is a section of the paging file mapped twice, never writable and executable at
// once: where the CPU runs it, its code read-execute and its cells read-write, and elsewhere,
// read-write and never executable, where the engine writes code (shadow_writable_code). The
// section is reserved only (SEC_RESERVE); the engine commits the parts it uses
// (shadow_commit_code), and only those count against the commit limit. A fork starts a new
// process with an engine of its own (host/win32/fork.c), so a bank is only ever this process's.
enum { MAX_CODE_BANKS = 1024 };

static struct {
    SRWLOCK lock;
    struct {
        unsigned char *exec, *write;
        size_t size;
    } list[MAX_CODE_BANKS];
    size_t count;
} code_banks = {.lock = SRWLOCK_INIT};

static void *shadow_allocate_code(uintptr_t address, size_t size) {
    // Code banks never go in the arena, which holds guest memory only (core/mm/mm.h): a bank there
    // would move what the layout puts after it, as on Linux, where they stay out of the guest's
    // window (host/linux/shadow_x86_64.c). Away from the guest's code, a translation reaches guest memory
    // through registers, not RIP-relative operands (arch/x86_64/shadow_emit.c), and its bank can go
    // anywhere.
    if (address && address + size > MM_ARENA && address < MM_ARENA_END) return NULL;
    HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_EXECUTE_READWRITE | SEC_RESERVE,
                                        (DWORD)((uint64_t)size >> 32), (DWORD)size, NULL);
    if (!section) return NULL;
    unsigned char *exec = MapViewOfFileEx(section, FILE_MAP_WRITE | FILE_MAP_EXECUTE, 0, 0, size, (void *)address);
    unsigned char *write = exec ? MapViewOfFileEx(section, FILE_MAP_WRITE, 0, 0, size, NULL) : NULL;
    CloseHandle(section); // the views keep it
    AcquireSRWLockExclusive(&code_banks.lock);
    // The slot of a released bank (size 0), or a new one.
    size_t index = 0;
    while (index < code_banks.count && code_banks.list[index].size) ++index;
    int listed = write && index < MAX_CODE_BANKS;
    if (listed) {
        code_banks.list[index].exec = exec;
        code_banks.list[index].write = write;
        __atomic_store_n(&code_banks.list[index].size, size, __ATOMIC_RELEASE);
        if (index == code_banks.count) __atomic_store_n(&code_banks.count, index + 1, __ATOMIC_RELEASE);
    }
    ReleaseSRWLockExclusive(&code_banks.lock);
    if (listed) return exec;
    if (write) UnmapViewOfFile(write);
    if (exec) UnmapViewOfFile(exec);
    return NULL;
}

// The bank holding `address`, by its index, or -1. The engine calls its host under its lock, so
// no bank comes or goes meanwhile.
static long code_bank_of(const void *address) {
    size_t count = __atomic_load_n(&code_banks.count, __ATOMIC_ACQUIRE);
    for (size_t i = 0; i < count; ++i) {
        size_t size = __atomic_load_n(&code_banks.list[i].size, __ATOMIC_ACQUIRE); // 0: released
        if ((uintptr_t)address - (uintptr_t)code_banks.list[i].exec < size) return (long)i;
    }
    return -1;
}

static int shadow_commit_code(void *address, size_t size, int cells) {
    if (cells) return VirtualAlloc(address, size, MEM_COMMIT, PAGE_READWRITE) == address ? 0 : -1;
    long index = code_bank_of(address);
    if (index < 0) return -1;
    unsigned char *write = code_banks.list[index].write + ((unsigned char *)address - code_banks.list[index].exec);
    return VirtualAlloc(address, size, MEM_COMMIT, PAGE_EXECUTE_READ) == address &&
                   VirtualAlloc(write, size, MEM_COMMIT, PAGE_READWRITE) == write
               ? 0
               : -1;
}

static unsigned char *shared_code(const void *address);

static unsigned char *shadow_writable_code(void *address, size_t size) {
    (void)size;
    unsigned char *shared_view = shared_code(address);
    if (shared_view) return shared_view;
    long index = code_bank_of(address);
    if (index < 0) ExitProcess(125);
    return code_banks.list[index].write + ((unsigned char *)address - code_banks.list[index].exec);
}

// A bank's slot stays, empty, for the next bank (shadow_allocate_code).
static void shadow_release_code(void *address, size_t size) {
    (void)size;
    long index = code_bank_of(address);
    if (index < 0) return;
    UnmapViewOfFile(code_banks.list[index].write);
    UnmapViewOfFile(address);
    __atomic_store_n(&code_banks.list[index].size, 0, __ATOMIC_RELEASE);
}

// ---- Shared banks (engine/shadow/x86_64.h, X86SharedBanks; refactor/27-shared-translations.md) ----
//
// The instance's processes share translations of code that is the same in all of them, in banks
// at the same address in each. Windows has no fork that copies them, so they are sections the
// instance's broker holds (Instance.hold_handle), which the instance's first worker makes
// (shared_create) and records, with their address, in the instance's memory (KernelCodeShare.host);
// every later worker, a fork child or an execve's new worker, fetches its own handles of them
// (Instance.fetch_handle) and maps them there as it starts its engine (shared_join), before it has
// any bank of its own. A worker that finds the address taken, or cannot map them, shares nothing
// and translates as before. Each bank, from its address:
//
// - its header: a section of the process's own, mapped twice as a bank of its own is (code_banks);
// - its code: a view of the instance's code section, read-execute, and the process's one writable
//   view of all of it elsewhere, where the engine writes code and links;
// - its cells: a copy-on-write view of the instance's template section, whose pages the engine
//   fills as it hands them out (shared_cells_template); reset_cells maps it anew.
//
// Both sections are reserved only (SEC_RESERVE); a page is committed once, by the process that
// hands it out (shared_prepare_code, shared_cells_template), and then every view sees it, as
// commit is the section's. The banks go at the end of the arena, where shadow_allocate_code puts
// a process's own banks for the code of the guest's libraries and interpreter, which the arena
// fills from its end: within reach of their code (a RIP-relative operand keeps its disp32) and of
// the process's own banks. The program image at MM_ARENA_PROGRAMS is out of reach of any bank, as
// on Linux: the arena holds guest memory only.

// Fewer banks than Linux's: Windows charges a copy-on-write view's commit for all of it as it is
// mapped (each page may become the process's own), X86_SHARED_CELL_BYTES a bank in each process
// that shares. SHARED_PLACES: where shared_create tries, every bank's size from the arena's end.
enum { SHARED_BANKS = 4, SHARED_PLACES = 64, SHARED_READY = 1 };

// What the instance's first worker records in KernelCodeShare.host, under its lock word.
typedef struct {
    uint64_t state; // SHARED_READY once the rest is set
    uint64_t base, count, token;
    int64_t code, cells; // the broker's holds of the code section and of the cells' template
} SharedRecord;
_Static_assert(sizeof(SharedRecord) <= sizeof(((KernelCodeShare *)0)->host), "the host's record of the banks");

typedef struct {
    unsigned char *base; // NULL: the process shares nothing
    size_t count;
    // The code's section only while the views are made (shared_map); the template's for good
    // (shared_reset_cells maps its views anew).
    HANDLE code_section, cells_section;
    unsigned char *code, *cells; // the writable views of the code and of the template
    unsigned char cells_gone[SHARED_BANKS]; // shared_reset_cells
    KernelCodeShare *area;
    X86SharedBanks banks;
} SharedBanks;

static SharedBanks shared;

// The writable view of shared code at `address`, NULL when it is not a shared bank's code.
static unsigned char *shared_code(const void *address) {
    size_t offset = (uintptr_t)address - (uintptr_t)shared.base;
    if (!shared.base || offset >= shared.count * X86_SHARED_BANK_BYTES) return NULL;
    size_t in_bank = offset % X86_SHARED_BANK_BYTES;
    return in_bank >= X86_SHARED_HEADER_BYTES && in_bank < X86_SHARED_CODE_END ? shared.code + offset : NULL;
}

static unsigned char *shared_cells_template(uintptr_t address, size_t size) {
    unsigned char *at = shared.cells + (address - (uintptr_t)shared.base);
    return VirtualAlloc(at, size, MEM_COMMIT, PAGE_READWRITE) == at ? at : NULL;
}

static int shared_prepare_code(uintptr_t address, size_t size) {
    unsigned char *write = shared.code + (address - (uintptr_t)shared.base);
    return VirtualAlloc(write, size, MEM_COMMIT, PAGE_READWRITE) == write &&
                   VirtualAlloc((void *)address, size, MEM_COMMIT, PAGE_EXECUTE_READ) == (void *)address
               ? 0
               : -1;
}

// Maps [at, at + size) of `section` from `offset` with `protection` (`access` without placeholders)
// at `at`, which is a placeholder of its own (with them) or free. 0, or -1.
static int shared_view(HANDLE section, unsigned char *at, uint64_t offset, size_t size, DWORD protection, DWORD access) {
    const WindowsPlaceholders *api = windows_placeholders();
    void *mapped = api ? api->map(section, GetCurrentProcess(), at, offset, size, MEM_REPLACE_PLACEHOLDER, protection,
                                  NULL, 0)
                       : MapViewOfFileEx(section, access, (DWORD)(offset >> 32), (DWORD)offset, size, at);
    if (mapped == at) return 0;
    if (mapped) UnmapViewOfFile(mapped);
    return -1;
}

// The cells of a shared bank, its template's again: its copy-on-write view mapped anew, which
// drops the pages the process wrote. A view of the same elsewhere first takes the commit the new
// one needs (a copy-on-write view is charged in full as it is mapped): without it, the old view
// stays. The new one may still not come (without placeholders another thread may have taken the
// address meanwhile, or the commit went to another process): the bank then has no cells, which
// the engine touches no more, and is never reset again (shared.cells_gone).
static int shared_reset_cells(uintptr_t address, size_t size) {
    const WindowsPlaceholders *api = windows_placeholders();
    unsigned char *at = (unsigned char *)address;
    uint64_t offset = address - (uintptr_t)shared.base;
    size_t bank = (size_t)(offset / X86_SHARED_BANK_BYTES);
    if (shared.cells_gone[bank]) return -1;
    void *trial = MapViewOfFileEx(shared.cells_section, FILE_MAP_COPY, (DWORD)(offset >> 32), (DWORD)offset, size, NULL);
    if (!trial) return -1;
    UnmapViewOfFile(trial);
    if (api) api->unmap(GetCurrentProcess(), at, MEM_PRESERVE_PLACEHOLDER);
    else UnmapViewOfFile(at);
    if (!shared_view(shared.cells_section, at, offset, size, PAGE_WRITECOPY, FILE_MAP_COPY)) return 0;
    shared.cells_gone[bank] = 1;
    return -1;
}

// Which pages a process wrote is not asked of the host here: the engine reads them all.
static int shared_written_cells(uintptr_t address, size_t pages, unsigned char *written) {
    (void)address, (void)pages, (void)written;
    return -1;
}

static void shared_lock(void) { kernel_ptable_lock_word(&worker.instance.local.processes, &shared.area->lock); }
static int shared_try_lock(void) { return kernel_ptable_try_lock_word(&worker.instance.local.processes, &shared.area->lock); }
static void shared_unlock(void) { kernel_ptable_unlock_word(&shared.area->lock); }

// Lists a shared bank's header, a section of the process's own of X86_SHARED_HEADER_BYTES mapped at
// `at`, as a bank of the process's own (code_banks), which the engine commits and writes as one.
// Its slot of the list stays taken while the process lives, as a bank's does: the banks are never
// unmapped once the engine has them (shared_unmap empties the slots of banks that never got there).
static int shared_header(unsigned char *at) {
    HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_EXECUTE_READWRITE | SEC_RESERVE, 0,
                                        X86_SHARED_HEADER_BYTES, NULL);
    if (!section) return -1;
    int error = shared_view(section, at, 0, X86_SHARED_HEADER_BYTES, PAGE_EXECUTE_READWRITE,
                            FILE_MAP_WRITE | FILE_MAP_EXECUTE);
    unsigned char *write = error ? NULL : MapViewOfFileEx(section, FILE_MAP_WRITE, 0, 0, X86_SHARED_HEADER_BYTES, NULL);
    CloseHandle(section); // the views keep it
    AcquireSRWLockExclusive(&code_banks.lock);
    size_t index = code_banks.count;
    int listed = write && index < MAX_CODE_BANKS;
    if (listed) {
        code_banks.list[index].exec = at;
        code_banks.list[index].write = write;
        __atomic_store_n(&code_banks.list[index].size, (size_t)X86_SHARED_HEADER_BYTES, __ATOMIC_RELEASE);
        __atomic_store_n(&code_banks.count, index + 1, __ATOMIC_RELEASE);
    }
    ReleaseSRWLockExclusive(&code_banks.lock);
    if (listed) return 0;
    if (write) UnmapViewOfFile(write);
    if (!error) UnmapViewOfFile(at);
    return -1;
}

// Gives back what shared_map mapped of the banks at `base` and the address space under them.
static void shared_unmap(unsigned char *base, size_t size) {
    const WindowsPlaceholders *api = windows_placeholders();
    MEMORY_BASIC_INFORMATION run;
    for (unsigned char *at = base; at < base + size; at += run.RegionSize) {
        if (!VirtualQuery(at, &run, sizeof(run))) break;
        if (run.Type == MEM_MAPPED) {
            // A header's: off the list of the process's banks (it is the last ones added).
            for (size_t i = 0; i < code_banks.count; ++i)
                if (code_banks.list[i].exec == at && code_banks.list[i].size) {
                    UnmapViewOfFile(code_banks.list[i].write);
                    __atomic_store_n(&code_banks.list[i].size, 0, __ATOMIC_RELEASE);
                }
            if (api) api->unmap(GetCurrentProcess(), at, MEM_PRESERVE_PLACEHOLDER);
            else UnmapViewOfFile(at);
        }
    }
    if (api)
        for (unsigned char *at = base; at < base + size; at += run.RegionSize) {
            if (!VirtualQuery(at, &run, sizeof(run))) break;
            if (run.State == MEM_RESERVE) VirtualFree(at, 0, MEM_RELEASE);
        }
}

// Maps the banks the sections hold at `base` (shared.code_section, shared.cells_section), with the
// writable views: 0, or -1 with nothing left mapped (the address is taken, or the host has no
// memory for the views).
static int shared_map(unsigned char *base, size_t count) {
    const WindowsPlaceholders *api = windows_placeholders();
    size_t size = count * X86_SHARED_BANK_BYTES;
    if (api) {
        if (!api->reserve(NULL, base, size, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0)) return -1;
    } else {
        MEMORY_BASIC_INFORMATION run;
        if (!VirtualQuery(base, &run, sizeof(run)) || run.State != MEM_FREE ||
            (uintptr_t)run.BaseAddress + run.RegionSize < (uintptr_t)base + size)
            return -1;
    }
    int error = 0;
    for (size_t i = 0; i < count && !error; ++i) {
        unsigned char *bank = base + i * X86_SHARED_BANK_BYTES;
        size_t offset = i * X86_SHARED_BANK_BYTES, cells = X86_SHARED_BANK_BYTES - X86_SHARED_CELL_BYTES;
        // Each part of the bank a placeholder of its own: header, code, the gap (which stays one), cells.
        if (api)
            error = !VirtualFree(bank, X86_SHARED_HEADER_BYTES, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) ||
                    !VirtualFree(bank + X86_SHARED_HEADER_BYTES, X86_SHARED_CODE_END - X86_SHARED_HEADER_BYTES,
                                 MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) ||
                    !VirtualFree(bank + X86_SHARED_CODE_END, cells - X86_SHARED_CODE_END,
                                 MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) ||
                    (i + 1 < count &&
                     !VirtualFree(bank + cells, X86_SHARED_CELL_BYTES, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER));
        if (!error) error = shared_header(bank);
        if (!error)
            error = shared_view(shared.code_section, bank + X86_SHARED_HEADER_BYTES, offset + X86_SHARED_HEADER_BYTES,
                                X86_SHARED_CODE_END - X86_SHARED_HEADER_BYTES, PAGE_EXECUTE_READ,
                                FILE_MAP_READ | FILE_MAP_EXECUTE);
        if (!error)
            error = shared_view(shared.cells_section, bank + cells, offset + cells, X86_SHARED_CELL_BYTES, PAGE_WRITECOPY,
                                FILE_MAP_COPY);
    }
    shared.code = error ? NULL : MapViewOfFileEx(shared.code_section, FILE_MAP_WRITE, 0, 0, size, NULL);
    shared.cells = shared.code ? MapViewOfFileEx(shared.cells_section, FILE_MAP_WRITE, 0, 0, size, NULL) : NULL;
    if (shared.cells) {
        shared.base = base;
        shared.count = count;
        return 0;
    }
    if (shared.code) UnmapViewOfFile(shared.code);
    shared.code = NULL;
    shared_unmap(base, size);
    return -1;
}

// The index of the instance's translations (KernelCodeShareArea), which the instance's memory holds
// reserved (host/win32/broker.c): committed, in the process's view of it, by each process that
// shares, as pipe buffers are (Instance.commit_reserved). Committing pages another process committed
// keeps what they hold.
static int shared_commit_index(void) {
    KernelCodeShareArea *index = &worker.instance.local.shared->code_share_area;
    return VirtualAlloc(index, sizeof(*index), MEM_COMMIT, PAGE_READWRITE) != NULL; // from the page it starts on
}

// The instance's first worker: makes the banks' sections, maps them at the first free place from
// the arena's end, and records them for the instance's later workers, whose broker holds them.
// --debug shadow-no-share: none, and no process of the instance shares.
static void shared_create(void) {
    Instance *instance = &worker.instance.local.instance;
    KernelCodeShare *area = &worker.instance.local.shared->code_share;
    if (debug_option("shadow-no-share") || !instance->hold_handle) return;
    if (!shared_commit_index()) return;
    size_t size = SHARED_BANKS * (size_t)X86_SHARED_BANK_BYTES;
    shared.code_section = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_EXECUTE_READWRITE | SEC_RESERVE,
                                             (DWORD)((uint64_t)size >> 32), (DWORD)size, NULL);
    shared.cells_section = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE | SEC_RESERVE,
                                              (DWORD)((uint64_t)size >> 32), (DWORD)size, NULL);
    SharedRecord record = {.count = SHARED_BANKS};
    int error = !shared.code_section || !shared.cells_section || windows_get_random(&record.token, sizeof(record.token));
    for (size_t place = 0; !error && place < SHARED_PLACES && !shared.base; ++place)
        shared_map((unsigned char *)(uintptr_t)(MM_ARENA_END + place * X86_SHARED_BANK_BYTES), SHARED_BANKS);
    if (!error && shared.base) {
        error = instance->hold_handle(instance, (int64_t)(uintptr_t)shared.code_section, &record.code);
        if (!error && (error = instance->hold_handle(instance, (int64_t)(uintptr_t)shared.cells_section, &record.cells)))
            instance->release_handle(instance, record.code);
        record.base = (uint64_t)(uintptr_t)shared.base;
        record.state = SHARED_READY;
    }
    if (error || !shared.base) {
        if (shared.base) {
            UnmapViewOfFile(shared.code);
            UnmapViewOfFile(shared.cells);
            shared_unmap(shared.base, size);
        }
        if (shared.code_section) CloseHandle(shared.code_section);
        if (shared.cells_section) CloseHandle(shared.cells_section);
        shared = (SharedBanks){0};
        return;
    }
    kernel_ptable_lock_word(&worker.instance.local.processes, &area->lock);
    memcpy(area->host, &record, sizeof(record));
    kernel_ptable_unlock_word(&area->lock);
    CloseHandle(shared.code_section); // the views and the broker's hold keep it
    shared.code_section = NULL;
    shared.area = area;
}

// A later worker of the instance (a fork child, an execve's new worker): maps the banks the first
// one recorded, where it did, with handles of its own from the broker.
static void shared_join(void) {
    Instance *instance = &worker.instance.local.instance;
    KernelCodeShare *area = &worker.instance.local.shared->code_share;
    SharedRecord record;
    kernel_ptable_lock_word(&worker.instance.local.processes, &area->lock);
    memcpy(&record, area->host, sizeof(record));
    kernel_ptable_unlock_word(&area->lock);
    int64_t code, cells;
    if (!instance->fetch_handle || record.state != SHARED_READY || record.count > SHARED_BANKS ||
        !shared_commit_index() || instance->fetch_handle(instance, record.code, 0, &code))
        return;
    if (instance->fetch_handle(instance, record.cells, 0, &cells)) {
        CloseHandle((HANDLE)(uintptr_t)code);
        return;
    }
    shared.code_section = (HANDLE)(uintptr_t)code;
    shared.cells_section = (HANDLE)(uintptr_t)cells;
    int error = shared_map((unsigned char *)(uintptr_t)record.base, (size_t)record.count);
    CloseHandle(shared.code_section); // the views keep it
    shared.code_section = NULL;
    if (error) {
        CloseHandle(shared.cells_section);
        shared.cells_section = NULL;
        return;
    }
    shared.area = area;
}

// The banks for the engine (start_engine): made by the instance's first worker, joined by its later
// ones. NULL for a process that does not share: a restored one (worker.share is none), whose memory
// may need their address, or where they could not be mapped.
static int shared_image_identity(uint64_t slot, uint64_t generation, uint64_t identity[7], int *persistent) {
    KernelImageKey key;
    if (kernel_image_identity(&worker.instance.local.instance, slot, generation, &key, persistent)) return -1;
    const uint64_t words[7] = {key.dev, key.ino, key.size, (uint64_t)key.mtime_sec, (uint64_t)key.mtime_nsec,
                               (uint64_t)key.ctime_sec, (uint64_t)key.ctime_nsec};
    memcpy(identity, words, sizeof(words));
    return 0;
}

static const X86SharedBanks *shared_banks(void) {
    if (worker.share == WORKER_SHARE_CREATE) shared_create();
    else if (worker.share == WORKER_SHARE_JOIN) shared_join();
    if (!shared.base) return NULL;
    SharedRecord record;
    memcpy(&record, shared.area->host, sizeof(record));
    shared.banks = (X86SharedBanks){
        .base = (uintptr_t)shared.base, .count = shared.count, .token = record.token,
        .area = worker.instance.local.shared->code_share_area.bytes,
        .area_bytes = sizeof(worker.instance.local.shared->code_share_area.bytes),
        .lock = shared_lock, .try_lock = shared_try_lock, .unlock = shared_unlock,
        .cells_template = shared_cells_template, .reset_cells = shared_reset_cells,
        .prepare_code = shared_prepare_code, .written_cells = shared_written_cells,
        .image_identity = shared_image_identity,
    };
    return &shared.banks;
}

static void *shadow_allocate_tables(size_t size) {
    return VirtualAlloc(NULL, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
}

// Decommitted and committed again, the pages are zero when first touched.
static void shadow_clear_tables(void *address, size_t size) {
    if (!VirtualFree(address, size, MEM_DECOMMIT) || VirtualAlloc(address, size, MEM_COMMIT, PAGE_READWRITE) != address)
        ExitProcess(125);
}

// The process an engine serves (X86ShadowHost.context), while one runs in it.
static WorkerProcess *engine_process(void *context) { return ((WindowsEngine *)context)->process; }

static int shadow_protect_page(void *context, uint64_t page, int writable) {
    DWORD old;
    return VirtualProtect(guest_memory_data(&engine_process(context)->image.memory, page), 4096,
                          writable ? PAGE_READWRITE : PAGE_READONLY, &old) ? 0 : -1;
}

// ---- A guest window (host/win32/window_memory.h, --debug window) ------------------------------------
//
// GS is the TEB, which Windows' own code needs, and no API sets an FS base: translated code of a
// linear window finds its base in TLS slots of the TEB instead (X86ShadowHost.window_slot), which
// every thread that runs guest code sets first, to the base of the window of the process it runs for
// (window_thread). Two variants (arch/x86_64/window.h, --debug window-variant): the code loads the
// base from its slot for each access (X86_WINDOW_SLOT), or keeps it in r15 and the guest's r15 in
// the next slot (X86_WINDOW_REG, the default). refactor/22-single-process.md, section 16, has the
// measurements behind them. Every guest process of the host process has a window of its own, of the
// same setting (worker.window).

// The first of the window's slots (arch/x86_64/shadow_abi.h, X86_WINDOW_WORD_*): X86_WINDOW_WORDS next
// to each other, the base and the words translated code keeps borrowed registers in (and for the reg
// variant the guest's r15).
static DWORD window_tls = TLS_OUT_OF_INDEXES;
static int window_reg;

// `count` TLS slots of the TEB's own 64 (TlsSlots, at 0x1480; the expansion slots are not at a fixed
// place) next to each other, the first in window_tls. TlsAlloc hands out the lowest free slot: those
// it hands out past the ones others took are next to each other.
static const char *take_window_slots(unsigned count) {
    DWORD taken[64];
    unsigned n = 0;
    while (n < 64) {
        DWORD index = TlsAlloc();
        if (index == TLS_OUT_OF_INDEXES) break;
        taken[n++] = index;
        if (index >= 64) break;
        unsigned run = 1;
        while (run < count && run < n && taken[n - 1 - run] + run == index) ++run;
        if (run == count) {
            window_tls = taken[n - count];
            for (unsigned i = 0; i + count < n; ++i) TlsFree(taken[i]);
            return NULL;
        }
    }
    for (unsigned i = 0; i < n; ++i) TlsFree(taken[i]);
    return "no TLS slots of the TEB for the guest window";
}

// `self`'s window, as the worker's setting asks (none without one), before any guest memory. NULL, or
// why there is none.
static const char *open_window(WorkerProcess *self) {
    const char *failure = windows_window_open(&self->window, &worker.window);
    if (failure) return failure;
    const GuestWindow *window = windows_window_view(&self->window);
    self->image.memory.window = window;
    if (window && guest_window_chunked(window)) return "a chunked guest window has no x86-64 variant on Windows yet";
    return NULL;
}

// The window --debug window and window-fork ask for, for the root or a fork child, once the
// switches are set and before any guest memory. NULL, or why there is none.
static const char *start_window(WorkerProcess *self) {
    const char *failure = window_setting_from_debug(&worker.window);
    if (failure) return failure;
    worker.fork_host = worker.window.fork_host;
    failure = open_window(self);
    if (failure || !self->image.memory.window) return failure;
    const char *variant = debug_option("window-variant");
    if (variant && strcmp(variant, "slot") && strcmp(variant, "reg")) return "--debug window-variant is not slot or reg";
    window_reg = !variant || !strcmp(variant, "reg");
    if ((failure = take_window_slots(X86_WINDOW_WORDS))) return failure;
    // The reg variant's threads keep their guest r15 in its slot, which the dispatcher finds so.
    if (window_reg) x86_window_reg_slot = (int32_t)(0x1480 + 8 * window_tls);
    return NULL;
}

// X86ShadowHost.window_slot: the slots' place in the TEB.
static int32_t window_slot(void) {
    return window_tls != TLS_OUT_OF_INDEXES ? (int32_t)(0x1480 + 8 * window_tls) : 0;
}

// The calling thread holds the base of `self`'s window in its slot before it runs guest code
// (`state` its thread state, whose window_words the engine reads borrowed registers from), and in
// the reg variant its guest r15 in the next slot.
static void window_thread(const WorkerProcess *self, X86ThreadState *state) {
    if (!self->image.memory.window) return;
    TlsSetValue(window_tls, (void *)self->image.memory.window->base);
    state->window_words = (uint64_t *)(void *)((unsigned char *)NtCurrentTeb() + window_slot());
}

// The engine translates guest code under the address space's lock, read side: the lock the
// dispatcher holds for writing while a system call changes the address space. A thread inside a
// system call whose class keeps the address space as it is (KERNEL_HELD_MEMORY, which `files`
// stands in for) takes nothing: a read lock of `mm` after `files` would be out of order. Whether
// it holds one does not change between a lock and its unlock.
static int shadow_holds_memory(void) {
    const KernelTask *task = kernel_current;
    return task && (task->locks_held & KERNEL_HELD_MEMORY);
}

static void shadow_lock_memory(void *context) {
    if (!shadow_holds_memory()) kernel_rwlock_read_lock(&engine_process(context)->process.locks.mm);
}

static void shadow_unlock_memory(void *context) {
    if (!shadow_holds_memory()) kernel_rwlock_read_unlock(&engine_process(context)->process.locks.mm);
}

// X86ShadowHost.try_lock_memory, for the diverter: the read side, if no thread holds or awaits the
// write side.
static int shadow_try_lock_memory(void *context) {
    return shadow_holds_memory() || TryAcquireSRWLockShared(&engine_process(context)->process.locks.mm);
}

// The engine cannot go on: the host process ends, whichever of its guest processes it was in, as on
// Linux (host/linux/shadow_x86_64.c).
static _Noreturn void shadow_fault(void *context, uint64_t guest_rip, X86ShadowFault fault) {
    (void)context, (void)guest_rip;
    // The exit statuses of the signals Linux would kill the process with.
    crash(fault == X86_SHADOW_FAULT_INTERNAL ? 125 : fault == X86_SHADOW_FAULT_ILLEGAL ? 132 : 139);
}

// ---- Faults, traps and kicks of guest threads --------------------------------------------------
//
// What Linux's host signals do on the Linux worker (host/linux/shadow_x86_64.c), a vectored exception handler
// does here. A write to a watched code page makes it writable again (x86_shadow_write_fault).
// An exception of translated code is the guest's, which the worker translates into the processor's exception
// (exception_of) for the engine to make the guest's signal of (x86_shadow_catch_exception). The
// engine then stops the thread at a safe point on its dispatch stack, where shadow_safe_point
// delivers the signal, as on Linux.
//
// Windows dispatches an exception on the stack the thread runs on, the guest's, below its RSP,
// where the worker has no say. Wine leaves the 128 bytes of the guest's red zone alone there
// (smoke.c's fault-redzone checks); Windows itself is not verified to, since its ABI has no red
// zone. The signal frame the kernel then builds for the guest's handler leaves it alone as Linux
// does (abi/x86_64). Nor can dispatch use another stack when that one is gone, so a guest that
// overflows its stack cannot take SIGSEGV on its alternate signal stack.
//
// Kicks use a flag checked on return from the dispatcher, and at the entries of blocks of code that
// changes. A thread in other translated code is diverted there (x86_shadow_divert_threads): the
// diverter, a host thread of its own, pauses it and has the engine unlink the block it is in.
// Single-step exceptions, Linux's way (x86_shadow_steer), would put a host frame below RSP even
// when a signal can be taken without a fault. That frame can overwrite a neighboring Go goroutine
// stack.

enum { RFLAGS_TF = 0x100 };

// The integer registers of a Windows CONTEXT (CONTEXT_CONTROL | CONTEXT_INTEGER), and back.
static void host_registers(GuestContext *regs, const CONTEXT *context) {
    *regs = (GuestContext){
        .r8 = context->R8, .r9 = context->R9, .r10 = context->R10, .r11 = context->R11,
        .r12 = context->R12, .r13 = context->R13, .r14 = context->R14, .r15 = context->R15,
        .rdi = context->Rdi, .rsi = context->Rsi, .rbp = context->Rbp, .rbx = context->Rbx,
        .rdx = context->Rdx, .rax = context->Rax, .rcx = context->Rcx, .rsp = context->Rsp,
        .rip = context->Rip, .rflags = context->EFlags,
    };
}

static void set_host_registers(CONTEXT *context, const GuestContext *regs) {
    context->R8 = regs->r8, context->R9 = regs->r9, context->R10 = regs->r10, context->R11 = regs->r11;
    context->R12 = regs->r12, context->R13 = regs->r13, context->R14 = regs->r14, context->R15 = regs->r15;
    context->Rdi = regs->rdi, context->Rsi = regs->rsi, context->Rbp = regs->rbp, context->Rbx = regs->rbx;
    context->Rdx = regs->rdx, context->Rax = regs->rax, context->Rcx = regs->rcx, context->Rsp = regs->rsp;
    context->Rip = regs->rip;
    context->EFlags = (DWORD)regs->rflags;
}

// The processor's exception a Windows exception record reports, and the PC the processor
// reports it at in *pc: the instruction's, or past it for a trap. 0 when it is none of the
// guest's.
static int exception_of(const EXCEPTION_RECORD *record, const CONTEXT *context, X86Exception *exception,
                        uint64_t *pc) {
    enum { FLOAT_INVALID = 0x01, FLOAT_DENORMAL = 0x02, FLOAT_DIVIDE = 0x04, FLOAT_OVERFLOW = 0x08,
           FLOAT_UNDERFLOW = 0x10, FLOAT_PRECISION = 0x20 };
    const ULONG_PTR *information = record->ExceptionInformation;
    *exception = (X86Exception){0};
    *pc = context->Rip;
    switch (record->ExceptionCode) {
    case EXCEPTION_ACCESS_VIOLATION:
    case EXCEPTION_IN_PAGE_ERROR:
        if (record->NumberParameters < 2) return 0;
        // A general-protection fault (a non-canonical address, a privileged instruction) is an
        // access violation at address ~0.
        if (information[1] == ~(ULONG_PTR)0) {
            exception->kind = X86_EXCEPTION_GENERAL_PROTECTION;
            return 1;
        }
        // information[0]: 0 a read, 1 a write, 8 an instruction fetch (DEP).
        *exception = (X86Exception){.kind = X86_EXCEPTION_PAGE_FAULT, .address = information[1],
                                    .unbacked = record->ExceptionCode == EXCEPTION_IN_PAGE_ERROR,
                                    .write = information[0] == 1, .fetch = information[0] == 8};
        return 1;
    case EXCEPTION_PRIV_INSTRUCTION: exception->kind = X86_EXCEPTION_GENERAL_PROTECTION; return 1;
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
    case EXCEPTION_INT_OVERFLOW: exception->kind = X86_EXCEPTION_DIVIDE; return 1;
    case EXCEPTION_ILLEGAL_INSTRUCTION: exception->kind = X86_EXCEPTION_INVALID_OPCODE; return 1;
    case EXCEPTION_DATATYPE_MISALIGNMENT: exception->kind = X86_EXCEPTION_ALIGNMENT; return 1;
    case EXCEPTION_BREAKPOINT:
        // The processor reports #BP past the instruction; Windows (and wine) one byte back from
        // there, which is INT3 itself.
        *pc = (uintptr_t)record->ExceptionAddress + 1;
        exception->kind = X86_EXCEPTION_BREAKPOINT;
        return 1;
    case EXCEPTION_FLT_INVALID_OPERATION:
    case EXCEPTION_FLT_STACK_CHECK: exception->fp_exceptions = FLOAT_INVALID; break;
    case EXCEPTION_FLT_DENORMAL_OPERAND: exception->fp_exceptions = FLOAT_DENORMAL; break;
    case EXCEPTION_FLT_DIVIDE_BY_ZERO: exception->fp_exceptions = FLOAT_DIVIDE; break;
    case EXCEPTION_FLT_OVERFLOW: exception->fp_exceptions = FLOAT_OVERFLOW; break;
    case EXCEPTION_FLT_UNDERFLOW: exception->fp_exceptions = FLOAT_UNDERFLOW; break;
    case EXCEPTION_FLT_INEXACT_RESULT: exception->fp_exceptions = FLOAT_PRECISION; break;
    case STATUS_FLOAT_MULTIPLE_FAULTS:
    case STATUS_FLOAT_MULTIPLE_TRAPS: // SSE: the unmasked exceptions MXCSR has raised
        exception->fp_exceptions = context->MxCsr & ~(context->MxCsr >> 7) & 0x3f;
        break;
    default: return 0;
    }
    exception->kind = X86_EXCEPTION_FLOATING_POINT;
    return 1;
}

// A write to host address `written` faulted: when it is to a code page that the engine of the guest
// memory holding it watches, the engine makes it writable again (1). A guest thread writes its own
// process's memory; another thread (of the host's, which runs no guest code) any process's, whose
// engine stays open meanwhile (the list's lock, as divert_all).
static int write_watched(const WindowsEngine *engine, uintptr_t written) {
    const WorkerProcess *process = engine->process;
    const GuestWindow *window = process ? process->image.memory.window : NULL;
    if (!process || (window && !guest_window_holds(window, written))) return 0;
    return x86_shadow_write_fault(engine->shadow, NULL, window ? guest_window_guest(window, written) : written, NULL,
                                  NULL);
}

static int use_engine(WindowsEngine *engine);
static void let_go_engine(WindowsEngine *engine);

static int watched_write(const WindowsThread *thread, uintptr_t written) {
    if (thread) return write_watched(worker_process(thread->guest.task.process)->engine, written);
    int watched = 0;
    for (WindowsEngine *engine = __atomic_load_n(&worker.engines, __ATOMIC_ACQUIRE); engine && !watched;
         engine = __atomic_load_n(&engine->next, __ATOMIC_ACQUIRE)) {
        if (!use_engine(engine)) continue;
        watched = write_watched(engine, written);
        let_go_engine(engine);
    }
    return watched;
}

static LONG WINAPI shadow_exception(EXCEPTION_POINTERS *pointers) {
    const EXCEPTION_RECORD *record = pointers->ExceptionRecord;
    CONTEXT *context = pointers->ContextRecord;
    WindowsThread *thread = active;
    GuestContext regs;
    if (record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && record->NumberParameters >= 2 &&
        record->ExceptionInformation[0] == 1 && watched_write(thread, (uintptr_t)record->ExceptionInformation[1]))
        return EXCEPTION_CONTINUE_EXECUTION;
    if (!thread) return EXCEPTION_CONTINUE_SEARCH;
    X86ThreadState *state = &thread->shadow;
    host_registers(&regs, context);
    if (record->ExceptionCode == EXCEPTION_SINGLE_STEP) {
        // The guest cannot single-step translated instructions with the hardware trap flag.
        context->EFlags &= ~(DWORD)RFLAGS_TF;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    X86Exception exception;
    uint64_t pc;
    if (!exception_of(record, context, &exception, &pc)) return EXCEPTION_CONTINUE_SEARCH;
    regs.rip = pc;
    if (!x86_shadow_catch_exception(state, &regs, &exception)) return EXCEPTION_CONTINUE_SEARCH;
    set_host_registers(context, &regs);
    return EXCEPTION_CONTINUE_EXECUTION;
}

static _Noreturn void exit_guest_thread(unsigned status);
static void end_killed_vfork(KernelTask *task, GuestContext *regs);
static int ends_alone(const WorkerProcess *self);
static _Noreturn void die(KernelTask *task, int signal);

// X86ShadowHost.safe_point: the thread's pending signals delivered, or the signal of its
// instruction's fault, with its guest registers in `state`, under the delivery lock class
// (KSYS_LOCK_SIGNAL: the memory map for the signal frame, the dispositions); or its end, when
// another thread's execve ends it (kernel_exec_end_threads); or where it stays while its process
// is frozen (kernel_signal_park).
// Mirror: engine/shadow/aarch64.h:aarch64_shadow_safe_point
static void shadow_safe_point(X86ThreadState *state, const X86ShadowSignal *signal) {
    KernelTask *task = &active->guest.task;
    // A fault the guest cannot handle: the engine has no guest registers to give its handler. It
    // ends the process (alone, when it is not the host process's root), or a vfork child alone.
    int fatal = signal && !signal->precise;
    if (fatal && !kernel_vfork_active(task->process) && !ends_alone(worker_process(task->process)))
        task->process->host->proc->default_action(signal->signal);
    active->fs_base = state->fs_base;
    GuestContext regs;
    x86_shadow_save_context(&regs, state);
    if (signal) x86_shadow_fault_context(&regs, signal);
    kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
    if (task->exiting) {
        kernel_lock_release(task);
        exit_guest_thread(0);
    }
    if (fatal && !kernel_vfork_active(task->process)) die(task, signal->signal);
    task->regs = &regs;
    if (fatal) kernel_vfork_kill(task->process, signal->signal);
    else if (signal) kernel_signal_fault(task, signal->signal, signal->code, signal->address);
    else kernel_signal_deliver(task);
    if (kernel_vfork_killed(task->process)) end_killed_vfork(task, &regs);
    kernel_signal_park(task, &regs); // the process is frozen (kernel_signal_freeze)
    task->regs = NULL;
    if (task->exiting) { // a signal's default action ended its process alone (kernel_process_end_apply)
        kernel_lock_release(task);
        exit_guest_thread(0);
    }
    kernel_lock_release(task);
    x86_shadow_load_context(state, &regs);
}

// The diverter (above): woken by each kick, it diverts the threads asked to stop, in every engine of
// the host process, until none is left to, and sleeps again.
static HANDLE diverter_wake;

// An engine that is open, which stays so until let go of (close_engine waits): the engine's host
// calls reach its process (engine_process) meanwhile. 0 for a closed one.
static int use_engine(WindowsEngine *engine) {
    AcquireSRWLockShared(&worker.engines_lock);
    int open = engine->process && !engine->closing;
    if (open) __atomic_add_fetch(&engine->using, 1, __ATOMIC_ACQ_REL);
    ReleaseSRWLockShared(&worker.engines_lock);
    return open;
}

static void let_go_engine(WindowsEngine *engine) { __atomic_sub_fetch(&engine->using, 1, __ATOMIC_ACQ_REL); }

// Each engine in turn, which a pass may wait in for its threads (pause_unlocked): no lock is held
// across it, or the threads it waits for could wait on it.
static int divert_all(void) {
    int left = 0;
    for (WindowsEngine *engine = __atomic_load_n(&worker.engines, __ATOMIC_ACQUIRE); engine;
         engine = __atomic_load_n(&engine->next, __ATOMIC_ACQUIRE)) {
        if (!use_engine(engine)) continue;
        left |= x86_shadow_divert_threads(engine->shadow);
        let_go_engine(engine);
    }
    return left;
}

static DWORD WINAPI divert_threads(void *unused) {
    (void)unused;
    for (;;) {
        WaitForSingleObject(diverter_wake, INFINITE);
        // A thread left to run a little is paused again soon: it is between two blocks, or in
        // code whose blocks poll, for a few instructions as a rule.
        for (unsigned round = 0; divert_all(); ++round)
            if (round < 64) SwitchToThread();
            else Sleep(1);
    }
    return 0;
}

static WindowsThread *thread_of_state(X86ThreadState *state) {
    return (WindowsThread *)((char *)state - offsetof(WindowsThread, shadow));
}

// X86ShadowHost.pause_thread: GetThreadContext returns once the thread is stopped.
static uintptr_t shadow_pause_thread(X86ThreadState *state) {
    HANDLE host = thread_of_state(state)->host;
    if (!host || SuspendThread(host) == (DWORD)-1) return 0;
    _Alignas(16) CONTEXT context = {.ContextFlags = CONTEXT_CONTROL};
    if (!GetThreadContext(host, &context)) {
        ResumeThread(host);
        return 0;
    }
    return (uintptr_t)context.Rip;
}

static void shadow_resume_thread(X86ThreadState *state) { ResumeThread(thread_of_state(state)->host); }

// X86ShadowHost.paused_registers and set_paused_registers, of a thread shadow_pause_thread stopped.
static int shadow_paused_registers(X86ThreadState *state, GuestContext *regs) {
    _Alignas(16) CONTEXT context = {.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER};
    if (!GetThreadContext(thread_of_state(state)->host, &context)) return -1;
    host_registers(regs, &context);
    return 0;
}

static int shadow_set_paused_registers(X86ThreadState *state, const GuestContext *regs) {
    _Alignas(16) CONTEXT context = {.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER};
    HANDLE host = thread_of_state(state)->host;
    if (!GetThreadContext(host, &context)) return -1;
    set_host_registers(&context, regs);
    return SetThreadContext(host, &context) ? 0 : -1;
}

// windows_threads_set_kick: request a safe point without generating a host exception.
static void kick_thread(WindowsGuestThread *guest) {
    WindowsThread *thread = (WindowsThread *)((char *)guest - offsetof(WindowsThread, guest));
    if (thread == active) return; // in a system call: it takes its signals as the call ends
    x86_shadow_request_safe_point(&thread->shadow);
    SetEvent(diverter_wake);
}

// X86ShadowHost.kick: the engine only kicks threads it lists, which have not ended yet.
static void shadow_kick(X86ThreadState *state) { kick_thread(&thread_of_state(state)->guest); }

static int64_t finish_vfork(KernelTask *task, int64_t result);

// The vDSO's clocks (core/task/vdso.h) read what the guest's RDTSC reads under the policy: the host's
// TSC where it is invariant (Windows then keeps QueryPerformanceCounter on it, the same on every
// CPU), or the emulated counter.
static void setup_vdso_clock(void) {
    GuestVdsoCounter counter = x86_shadow_vdso_counter(&worker.policy, NULL, 1);
    guest_vdso_clock_setup(&counter);
}

// The vDSO page of `self` (its image.vdso), as it now is, kept by the clock keeper: of the host
// process's guest processes, the one that loaded a program last (refactor/22-single-process.md, 15.6).
static void keep_vdso_clock(WorkerProcess *self) {
    if (!self->image.vdso.value) return;
    const unsigned char *page = guest_memory_data(&self->image.memory, self->image.vdso.value);
    MmSpace space = windows_memory_space(&self->image.memory, &self->image.allocations);
    guest_vdso_clock_attach(&space, &self->process.locks.mm, self->image.vdso,
                            ((const VdsoClockData *)(page + VDSO_VVAR_OFFSET))->version);
}

static int64_t exec_inprocess(KernelTask *task, KernelProgram *program);

// What /proc shows as its own process's: the root's program (the file system's), for any other
// guest process of the host process none (core/fs/procfs.c has it from the process table).
static KernelBuiltinMounts *shown_vfs(const WorkerProcess *self) {
    return self == worker.root ? &worker.mounts.vfs : NULL;
}

// execve: everything that can fail is done before the old program goes. Once the program is
// prepared, the process's other threads end (kernel_exec_end_threads), as on Linux, and the
// calling thread, whichever it is, runs the new program as the process's first. When another
// thread's execve ends this one meanwhile, the dispatcher ends it as the call returns.
static int64_t exec_guest(KernelTask *task, const uint64_t args[6]) {
    WorkerProcess *self = worker_process(task->process);
    const GuestMemory *memory = &self->image.memory;
    KernelProgram program = {0};
    KernelFiles *files = kernel_files_of(task);
    int error = kernel_exec_copy(files, memory, args[0], args[1], args[2], &program.exec);
    if (!error) error = kernel_program_prepare(files, GUEST_X86_64, &program);
    // The vfork child's program starts in a new guest process of this host process.
    if (!error && kernel_vfork_active(task->process) && worker.multi) return exec_inprocess(task, &program);
    if (!error && kernel_vfork_active(task->process)) {
        // The vfork child becomes a clean worker of its own, which runs the program.
        KernelHandoffFiles handoff = socket_handoff(NULL);
        int64_t started = kernel_exec_record_start(task, &program, &handoff, 0);
        kernel_program_release(&program);
        return started < 0 ? started : finish_vfork(task, started);
    }
    // The new image takes the old one's stack, which the other threads must be done with.
    if (!error) error = kernel_exec_end_threads(task);
    WindowsImage candidate;
    GuestAddress entry, sp;
    // A program that needs the old one's addresses (a static program linked where this one is) is
    // built once the old one is gone, past the point of no return.
    int replace = !error && windows_image_exec_overlaps(&program, &self->image);
    if (!error && !replace) error = windows_image_exec_build(&loader, &program, &self->image, &candidate, &entry, &sp);
    if (error) {
        kernel_program_release(&program);
        return error;
    }
    x86_shadow_reset_all(self->engine->shadow);
    // The point of no return: the robust list goes while the old program's memory is still there.
    kernel_process_exec(task, &program.exec);
    if (replace) {
        windows_image_exec_clear(&self->image);
        // As Linux, a failure from here on ends the process with SIGSEGV.
        if (windows_image_exec_build(&loader, &program, &self->image, &candidate, &entry, &sp)) {
            if (!ends_alone(self)) crash(139);
            kernel_program_release(&program);
            die(task, KERNEL_SIGSEGV);
        }
    }
    windows_image_exec_commit(&self->image, &candidate, &self->program, &program, shown_vfs(self), &self->files,
                              task);
    keep_vdso_clock(self);
    active->fs_base = 0;
    active->guest.clear_tid = 0;
    set_entry_state(self, active, entry, sp);
    return 0;
}

static void set_fs_base(uint64_t base) {
    active->fs_base = base;
    active->shadow.fs_base = base;
}

static int64_t arch_prctl(uint64_t code, uint64_t argument) {
    active->shadow.fs_base = active->fs_base;
    int64_t result = x86_shadow_arch_prctl(&active->shadow, code, argument);
    active->fs_base = active->shadow.fs_base;
    return result;
}

static int64_t futex_guest(WorkerProcess *self, const uint64_t args[6]) {
    return kernel_futex_op(&self->futex, &self->image.memory, args, &kernel_block_hooks);
}

// ---- Threads and signals (host/win32/threads.h, host/win32/signals.h) -----------------------------------

static void set_dispatch_stack(WindowsThread *thread, unsigned char *end) {
    thread->shadow.dispatch_sp = (void *)(((uintptr_t)end & ~(uintptr_t)15) - 16);
}

static unsigned __stdcall enter_child(void *argument) {
    WindowsThread *thread = argument;
    _Alignas(16) unsigned char dispatch_stack[DISPATCH_STACK_BYTES];
    set_dispatch_stack(thread, dispatch_stack + sizeof(dispatch_stack));
    if (WaitForSingleObject(thread->ready, INFINITE) != WAIT_OBJECT_0) ExitProcess(125);
    CloseHandle(thread->ready);
    if (thread->snapshot_staged && windows_snapshot_wait_release()) ExitProcess(125);
    active = thread;
    WorkerProcess *self = active_process();
    window_thread(self, &thread->shadow);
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
    thread->shadow.task = engine_task(thread);
    uintptr_t shadow_pc = x86_shadow_continue(&thread->shadow);
    x86_64_shadow_enter_asm(&thread->shadow, shadow_pc);
    ExitProcess(125);
}

// A thread (GUEST_CLONE_THREAD): core/ checked the flags and writes the tid words
// (core/task/sys_process.h); args are KernelCloneArgs and the table's tid, which is also the host
// identity it returns (the thread registry knows the thread by it).
static int64_t clone_thread(const uint64_t args[6]) {
    enum { SETTLS = KERNEL_CLONE_SETTLS, CHILD_CLEARTID = KERNEL_CLONE_CHILD_CLEARTID };
    uint64_t flags = args[0];
    if (args[1] < 4096 || !mapped(&active_process()->image.memory, args[1] - 4096, 4096, GUEST_WRITE)) return -14;

    WindowsThread *child = calloc(1, sizeof(*child));
    if (!child) return -12;
    child->ready = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!child->ready) {
        free(child);
        return -11;
    }
    HANDLE ready = child->ready;
    child->fs_base = flags & SETTLS ? args[4] : active->fs_base;
    if (flags & CHILD_CLEARTID) child->guest.clear_tid = args[3];
    // The dispatch stack is the child's own, set when it starts (enter_child).
    x86_shadow_thread_clone(&child->shadow, &active->shadow, NULL, args[1]);
    child->shadow.fs_base = child->fs_base;
    uint32_t tid = windows_thread_add(&child->guest, &active->guest, (uint32_t)args[5]);
    uintptr_t native = _beginthreadex(NULL, 0, enter_child, child, 0, NULL);
    if (!native) {
        windows_thread_remove(&child->guest);
        CloseHandle(ready);
        free(child);
        return -11;
    }
    __atomic_store_n(&child->host, (HANDLE)native, __ATOMIC_RELEASE); // closed as the thread exits
    kernel_task_link(&child->guest.task); // under clone's locks; it can be interrupted now
    if (!SetEvent(ready)) ExitProcess(125);
    return tid;
}

static int64_t guest_random(const GuestMemory *memory, const uint64_t args[6]) {
    if (args[2] & ~UINT64_C(7)) return -22;
    size_t size = args[1] > 256 * 1024 ? 256 * 1024 : (size_t)args[1];
    if (!size) return 0;
    size = guest_memory_prefix(memory, (GuestAddress){args[0]}, size, GUEST_WRITE);
    if (!size) return -14;
    if (BCryptGenRandom(NULL, guest_memory_data(memory, args[0]), (ULONG)size, BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
        return -5;
    return size;
}

static int64_t guest_nanosleep(const GuestMemory *memory, uint64_t address, uint64_t left) {
    return windows_nanosleep_guest(memory, address, left, &kernel_block_hooks);
}

// ---- Files -------------------------------------------------------------------------------------
//
// The guest's files are on core's mount table (core/fd/files.h), and core answers every file system
// call (core/fd/sys_file.h): the worker only says what is mounted where.

// The process /proc/self is: the calling thread's (a vfork child's on its thread).
static int64_t win_vfs_pid(void) { return kernel_current ? kernel_current->process->pid : worker.root->process.pid; }
static int64_t win_vfs_ppid(void) { return windows_instance_parent(&worker.instance, (int32_t)win_vfs_pid()); }

// The guest's file systems, from the sources in worker.mounts, for the root `self`.
static const char *mount_file_systems(WorkerProcess *self) {
    return windows_mounts_mount(&worker.mounts, &self->kernel_files, &self->files, GUEST_X86_64, &self->image.memory,
                                win_vfs_pid, win_vfs_ppid, &kernel_block_hooks);
}

// The root's descriptor table, with the worker's standard handles as 0, 1 and 2 unless a fork
// child adopts its parent's.
static void open_descriptor_table(WorkerProcess *self) {
    guest_fd_table_init(&self->files);
    windows_events_init_hooks(&self->files, kernel_block_hooks);
}

// The engine's settings, from the worker's options (--insn-policy, --cpu), as every x86-64 worker
// of the shadow engine reads them (x86_shadow_configure): its instruction policy, and the CPU the
// guest is shown (abi/cpu_model.h), which CPUID, XGETBV and the auxiliary
// vector show. A named baseline is also the guest's instruction set, which the engine holds it to
// (arch/x86_64/insn_isa.h). NULL, or what failed.
static const char *configure_engine(const WindowsWorkerOptions *options) {
    return x86_shadow_configure(options->start.insn_policy, options->start.cpu, &worker.policy, &worker.cpu);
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
    PART_HANDLES, PART_SOCKETS, PART_REQUEST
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
    uint32_t trace_mask;
    uint32_t debug_count; // the debugging switches, each ended by a NUL
    char debug[DEBUG_BYTES];
    GuestCpuModel cpu;
    X86InsnPolicy policy;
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
    uint64_t mapped_count;
    struct { uint64_t base, low, size; } mapped[128];
    LinuxSigAction actions[64];
} ForkProcess;

enum { FORK_XSAVE_BYTES = 4096 };

typedef struct {
    GuestContext regs; // its xsave points nowhere: the area follows
    _Alignas(64) unsigned char xsave[FORK_XSAVE_BYTES];
    uint64_t fs_base, clear_tid;
    uint64_t gs_base; // the guest's (arch_prctl ARCH_SET_GS), which a fork child keeps, as on Linux
    uint64_t set_tid; // CLONE_CHILD_SETTID: where the child writes its tid, or 0
    uint64_t signal_mask;
    LinuxStackT altstack;
} ForkThread;

// What every child worker takes: the worker's settings, in `process` for guest process `pid`, and
// the instance it joins.
static int snapshot_worker(WindowsSnapshot *snapshot, ForkProcess *process, int32_t pid) {
    *process = (ForkProcess){
        .pid = pid, .processes = (uintptr_t)windows_process_table_section(),
        .debug_count = debug_count, .cpu = worker.cpu, .policy = worker.policy,
        .trace_mask = linux_trace_mask(), .clock_offset = kernel_clock_offset_ns(),
    };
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
// child on its thread: its descriptors, file state and dispositions) but for its thread: `regs`,
// its TLS and its tid words. Returns its Windows process id, its host identity, or a negative errno.
static int64_t spawn_child(KernelTask *task, int32_t pid, const GuestContext *regs, uint64_t fs_base,
                           const KernelCloneArgs *request) {
    if (regs->xsave_size > FORK_XSAVE_BYTES) return -LINUX_ENOSYS;
    WorkerProcess *self = worker_process(task->process);
    WindowsImage *image = &self->image;
    KernelFiles *kernel_files = kernel_files_of(task);
    WindowsSnapshot *snapshot = windows_snapshot_new();
    static ForkProcess process; // big, and only the forking thread writes it, under KSYS_LOCK_ALL
    int error = snapshot ? snapshot_worker(snapshot, &process, pid) : -LINUX_ENOMEM;
    process.brk_start = image->brk_start;
    process.brk = image->brk;
    process.vdso = image->vdso.value;
    process.vdso_sigreturn = self->process.vdso_sigreturn;
    process.umask = kernel_files->fs->umask;
    process.mapped_count = image->mapped_count;
    const KernelExec *exec = &self->program.exec;
    strcpy(process.exec_path, exec->path);
    strcpy(process.program_path, exec->program);
    strcpy(process.cwd, kernel_files->fs->cwd.path);
    for (size_t index = 0; index < image->mapped_count; ++index) {
        const WindowsMappedElf *elf = &image->mapped[index];
        process.mapped[index].base = (uintptr_t)elf->base;
        process.mapped[index].low = elf->low;
        process.mapped[index].size = elf->size;
    }
    kernel_signal_copy_actions(task->process, process.actions);
    if (request->flags & KERNEL_CLONE_CLEAR_SIGHAND) kernel_signal_clear_actions(process.actions);

    static ForkThread thread;
    thread = (ForkThread){.regs = *regs, .fs_base = fs_base, .gs_base = active->shadow.gs_base,
                          .clear_tid = request->flags & KERNEL_CLONE_CHILD_CLEARTID ? request->child_tid : 0,
                          .set_tid = request->flags & KERNEL_CLONE_CHILD_SETTID ? request->child_tid : 0,
                          .signal_mask = task->signal_mask, .altstack = task->altstack};
    if (regs->xsave) memcpy(thread.xsave, regs->xsave, regs->xsave_size);
    thread.regs.xsave = NULL;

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
static int64_t start_exec(KernelTask *task, int32_t pid, const KernelHandoff *record) {
    (void)task;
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
    child->fs_base = active->fs_base;
    child->clear_tid = active->guest.clear_tid;
    int error = kernel_vfork_start(task, &child->child, host_of(task), sockets_of(task), request->flags, NULL);
    if (error) {
        free(child);
        return error;
    }
    if (request->flags & KERNEL_CLONE_SETTLS) set_fs_base(request->tls);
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
    set_fs_base(child->fs_base);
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

// A signal's default action ended the vfork child the thread runs (kernel_vfork_killed), as the
// thread delivered it with the guest's registers at `regs`: the child ends of it, and the thread
// goes on as the parent, its clone returning the child's pid, with its own signals delivered.
// Called with the delivery's locks held, which grow to all of them.
static void end_killed_vfork(KernelTask *task, GuestContext *regs) {
    int signal = kernel_vfork_killed(task->process);
    kernel_lock_release(task);
    kernel_lock_acquire(task, KSYS_LOCK_ALL);
    task->regs = regs;
    int64_t result = end_vfork(task, signal);
    task->process->abi->syscall_return(regs, result);
    task->regs = regs;
    kernel_signal_deliver(task);
}

// fork (GUEST_FORK): args are KernelCloneArgs and the child's guest pid. Returns the child's host
// identity, or 0 as a vfork child starts.
static int64_t fork_process(KernelTask *task, const uint64_t args[6]) {
    KernelCloneArgs request = {.flags = args[0], .stack = args[1], .parent_tid = args[2],
                               .child_tid = args[3], .tls = args[4]};
    GuestContext *regs = task->regs;
    if (!regs) return -LINUX_ENOSYS;
    if (request.flags & KERNEL_CLONE_VM) return start_vfork(task, &request);
    if (worker.multi) return kernel_inprocess_fork(worker.inprocess, task, host_of(task), &request, (int32_t)args[5]);
    // The fork handoff has no filter record. Refuse creating an unfiltered child.
    if (kernel_seccomp_mode(task)) return -LINUX_ENOTSUP;
    GuestContext child = *regs;
    task->process->abi->syscall_return(&child, 0);
    if (request.stack) task->process->abi->set_stack_pointer(&child, request.stack);
    return spawn_child(task, (int32_t)args[5], &child,
                       request.flags & KERNEL_CLONE_SETTLS ? request.tls : active->fs_base, &request);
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

// Ends the calling thread's guest process with `signal`, as Linux does when execve fails after the
// old program is gone or a fault the guest cannot take: the host process with it, unless the process
// ends alone. Called with the thread's locks held (the SIGNAL class at least).
static _Noreturn void die(KernelTask *task, int signal) {
    if (!ends_alone(worker_process(task->process))) task->process->host->proc->default_action(signal);
    kernel_process_end_request(task->process, signal);
    kernel_process_end_apply(task->process);
    kernel_lock_release(task);
    exit_guest_thread(0);
}

static KernelInprocessChild child_of(WorkerProcess *self) {
    return (KernelInprocessChild){.process = &self->process, .task = &self->main_thread.guest.task,
                                  .files = &self->files, .kernel_files = &self->kernel_files, .host = self};
}

static WorkerProcess *make_process(void);
static int open_engine(WorkerProcess *self);
static void close_engine(WorkerProcess *self);
static int build_first_program(WorkerProcess *self, GuestAddress *entry, GuestAddress *sp);

// KernelInprocessOps.process_new: a WorkerProcess with an empty window like the creator's, its futex
// table, and the engine of it.
static int process_new(void *context, KernelTask *creator, KernelInprocessChild *out) {
    (void)context;
    WorkerProcess *child = make_process();
    if (!child) return -LINUX_ENOMEM;
    const WorkerProcess *from = worker_process(creator->process);
    const char *failure = windows_image_set_page_size(&child->image, &guest_abi_x86_64);
    if (!failure) failure = open_window(child);
    if (failure || !child->image.memory.window) {
        windows_window_close(&child->window);
        free(child);
        return -LINUX_ENOMEM;
    }
    child->image.memory.objects = from->image.memory.objects;
    kernel_futex_init(&child->futex);
    kernel_futex_share(&child->futex, from->futex.shared);
    kernel_futex_table_words(&child->futex_words, &child->futex, &kernel_block_hooks, 1);
    child->process.futex_words = &child->futex_words;
    if (open_engine(child)) {
        windows_window_close(&child->window);
        free(child);
        return -LINUX_ENOMEM;
    }
    *out = child_of(child);
    return 0;
}

static MmSpace process_space(void *context, KernelProcess *process) {
    (void)context;
    WorkerProcess *self = worker_process(process);
    return windows_memory_space(&self->image.memory, &self->image.allocations);
}

// KernelInprocessOps.space_forked: the heap, the vDSO and the images the loader mapped are the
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
    image->mapped_count = from->mapped_count;
    for (size_t index = 0; index < from->mapped_count; ++index)
        image->mapped[index] = (WindowsMappedElf){.base = from->mapped[index].base, .low = from->mapped[index].low,
                                                  .size = from->mapped[index].size, .allocated = 1};
    const GuestRegion *stack = &image->memory.stack;
    windows_allocations_keep(&image->memory, &image->allocations, stack->start.value, stack->size);
}

// KernelInprocessOps.thread_fork: the engine's fork of the calling thread, with its TLS and its
// clear-tid word as clone asks.
static int thread_fork(void *context, KernelTask *parent, KernelInprocessChild *child, const KernelCloneArgs *request) {
    (void)context;
    WorkerProcess *self = child->host, *from = worker_process(parent->process);
    WindowsThread *first = &self->main_thread;
    first->fs_base = request->flags & KERNEL_CLONE_SETTLS ? request->tls : active->fs_base;
    first->guest.clear_tid = request->flags & KERNEL_CLONE_CHILD_CLEARTID ? request->child_tid : 0;
    // The child's engine starts from what its parent's shares (x86_shadow_fork_space).
    x86_shadow_fork_space(self->engine->shadow, from->engine->shadow);
    active->shadow.fs_base = active->fs_base;
    x86_shadow_thread_fork(&first->shadow, &active->shadow, self->engine->shadow, request->stack);
    first->shadow.fs_base = first->fs_base;
    return 0;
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
    windows_window_close(&self->window); // kept for the next process (guest_window_close)
    kernel_program_release(&self->program);
    if (!self->process.signalfds) free(self);
}

static const KernelInprocessOps inprocess_ops = {
    .process_new = process_new, .space = process_space, .space_forked = space_forked, .thread_fork = thread_fork,
    .load = load_program, .thread_start = thread_start, .process_release = process_release,
};

// execve of a vfork child (exec_guest, with `program` prepared and nothing ended yet): the clone's
// result, as finish_vfork's.
static int64_t exec_inprocess(KernelTask *task, KernelProgram *program) {
    int64_t started = kernel_inprocess_exec(worker.inprocess, task, host_of(task), &program->exec, program);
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
        .futex_words = &self->futex_words, .mounts = &worker.mounts};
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
    worker.policy = process->policy;
    kernel_clock_set_offset_ns(process->clock_offset);
    open_descriptor_table(self);
    windows_mounts_adopt(&worker.mounts, &process->mounts);
    const char *failure = mount_file_systems(self);
    if (failure) return failure;

    self->process = (KernelProcess){.machine = GUEST_X86_64, .abi = &guest_abi_x86_64, .memory = &self->image.memory,
                                    .vdso_sigreturn = process->vdso_sigreturn, .guest_host = &self->host};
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
    self->image.mapped_count = process->mapped_count;
    for (size_t index = 0; index < process->mapped_count; ++index)
        self->image.mapped[index] = (WindowsMappedElf){.base = (unsigned char *)(uintptr_t)process->mapped[index].base,
                                                 .low = process->mapped[index].low,
                                                 .size = (size_t)process->mapped[index].size};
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
    kernel_program_show(&worker.mounts.vfs, &self->program);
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

static int64_t operation(KernelTask *task, GuestOperation op, const uint64_t args[6]) {
    GuestFdTable *files = files_of(task); // the calling thread is `active`
    WorkerProcess *self = worker_process(task->process);
    GuestMemory *memory = &self->image.memory;
    if (op == GUEST_SHUTDOWN || op == GUEST_SENDTO || op == GUEST_RECVFROM) {
        const GuestFdResource *fd = guest_fd_get(files, (int)(uint32_t)args[0]);
        // A socket that core keeps as a kernel file (a socketpair end) sends and receives as it
        // writes and reads; one that takes socket calls whole (an AF_UNIX socket) gets them through
        // core, and any other file is not a socket (ENOTSOCK, from core).
        if (fd && guest_socket_kernel(*fd) && !(fd->ops && fd->ops->socket_call)) {
            if (op == GUEST_SHUTDOWN)
                return fd->ops->shutdown ? fd->ops->shutdown(fd->metadata, (int)args[1]) : -LINUX_EOPNOTSUPP;
            if (op == GUEST_SENDTO ? fd->ops->sendto != NULL : fd->ops->recvfrom != NULL)
                return guest_socket_operation(sockets_of(task), op, args);
            int writing = (op == GUEST_SENDTO);
            if (!mapped(memory, args[1], (size_t)args[2], writing ? GUEST_READ : GUEST_WRITE)) return -LINUX_EFAULT;
            int nb_msg = (args[3] & 0x40u) != 0; // MSG_DONTWAIT
            return windows_kernel_fd_rw(memory, *fd, (GuestAddress){args[1]},
                                        (size_t)args[2], writing, nb_msg ? NULL : &kernel_block_hooks);
        }
    }
    if (op >= GUEST_SOCKET && op <= GUEST_SENDMMSG) return guest_socket_operation(sockets_of(task), op, args);
    switch (op) {
    case GUEST_PIPE:
        return kernel_files_pipe(task->process->instance, files, memory, args[0], args[1]);
    case GUEST_TIMERFD_CREATE: return kernel_timerfd_create(files, (int)(uint32_t)args[0], (unsigned)args[1]);
    case GUEST_TIMERFD_SET: return kernel_timerfd_settime_guest(files, memory, args);
    case GUEST_TIMERFD_GET: return kernel_timerfd_gettime_guest(files, memory, args);
    case GUEST_FORK: return fork_process(task, args);
    case GUEST_EXECVE: return exec_guest(task, args);
    case GUEST_ARCH_PRCTL: return arch_prctl(args[0], args[1]);
    case GUEST_THREAD_BASES:
        active->shadow.fs_base = active->fs_base;
        x86_shadow_thread_bases(&active->shadow, (int)args[0], (uint64_t *)(uintptr_t)args[1]);
        active->fs_base = active->shadow.fs_base;
        return 0;
    case GUEST_CLONE_THREAD: return clone_thread(args);
    case GUEST_FUTEX: return futex_guest(self, args);
    case GUEST_MMAP: {
        int64_t address = windows_image_mmap(&loader, &self->image, files, args);
        // A library the loader mapped is an image (host/win32/image.c, map_library), whose code the
        // instance's processes share.
        enum { MAP_ANONYMOUS = 0x20 };
        if (address >= 0 && !(args[3] & MAP_ANONYMOUS)) x86_shadow_mapped_images(self->engine->shadow, (uint64_t)address, args[1]);
        return address;
    }
    case GUEST_MPROTECT:
        return windows_mprotect(memory, &self->image.allocations, args[0], args[1], args[2]);
    case GUEST_MSYNC: return windows_msync(memory, &self->image.allocations, args[0], args[1], args[2]);
    // Futex waiters on memory that is unmapped or moved keep waiting until they are woken or time
    // out, as on Linux: the futex table is keyed by address.
    case GUEST_MUNMAP: return windows_munmap(memory, &self->image.allocations, args[0], args[1]);
    case GUEST_MREMAP: return windows_mremap(memory, &self->image.allocations, args);
    case GUEST_BRK:
        // The heap starts where the program, the first image mapped, ends; a fork child and a
        // restored process know where.
        return (int64_t)windows_brk(memory, &self->image.allocations, self->image.brk_start,
                                    &self->image.brk, args[0]);
    case GUEST_GETRANDOM: return guest_random(memory, args);
    case GUEST_MADVISE:
        return windows_madvise(memory, &self->image.allocations, args[0], args[1], args[2]);
    case GUEST_MINCORE: return windows_mincore(memory, args[0], args[1], args[2]);
    case GUEST_CLOCK_GETTIME: case GUEST_CLOCK_GETRES: case GUEST_GETTIMEOFDAY: case GUEST_TIME:
        return linux_clock_operation(memory, op, args, windows_sample_clock);
    case GUEST_NANOSLEEP: return guest_nanosleep(memory, args[0], args[1]);
    case GUEST_CLOCK_NANOSLEEP: return windows_clock_nanosleep_guest(memory, args, &kernel_block_hooks);
    case GUEST_YIELD: SwitchToThread(); return 0;
    case GUEST_TEST_HANDLE: return test_handle(files, args);
    case GUEST_SET_TID_ADDRESS:
        if (args[0] && ((args[0] & 3) || !mapped(memory, args[0], sizeof(uint32_t), GUEST_WRITE))) return -14;
        active->guest.clear_tid = args[0];
        return 0; // core/ answers with the guest tid
    default:
        return -38;
    }
}

// GuestHost.map_file: shmat's mapping of a System V segment's file.
static int64_t map_file(KernelTask *task, const GuestFdResource *file, const uint64_t args[6]) {
    return windows_image_map_shared(&worker_process(task->process)->image, file, args);
}

// A guest process of this host process, empty: the root, which the worker's start fills, or one that
// a fork or a vfork child's execve makes (process_new). Its calls' host (GuestHost) and its sockets
// are its own descriptors', file state's and memory's. NULL without memory.
static WorkerProcess *make_process(void) {
    WorkerProcess *self = calloc(1, sizeof(*self));
    if (!self) return NULL;
    // Its own GuestHost: what core asks of this process for another (a tracee's registers, a
    // debugger's forced read of its memory: core/task/ptrace.c, core/task/remote.c) is its own.
    self->process = (KernelProcess){.machine = GUEST_X86_64, .abi = &guest_abi_x86_64, .memory = &self->image.memory,
                                    .guest_host = &self->host};
    kernel_locks_init(&self->process.locks, KERNEL_LOCKS_FINE);
    self->host = (GuestHost){.usage = windows_usage, .files = &self->files, .kernel_files = &self->kernel_files,
                             .operation = operation, .clone_fs_vfork = 1, .events = &windows_fd_events,
                             .map_file = map_file};
    self->sockets = (GuestSockets){.memory = &self->image.memory, .files = &self->files,
                                   .kernel_files = &self->kernel_files, .unlock = kernel_block_begin_current,
                                   .lock = kernel_block_end_current};
    self->main_thread.guest.task = (KernelTask){.process = &self->process};
    return self;
}

static void dump_shadow_stats_if_enabled(WorkerProcess *self) {
    if (debug_option("shadow-stats")) x86_shadow_print_stats(self->engine->shadow);
}

// Close guest files before the host process exits. The broker publishes the wait status
// together with the final CPU times when the job reports that this process has ended.
static _Noreturn void exit_process(KernelTask *task, unsigned status) {
    WorkerProcess *self = worker_process(task->process);
    dump_shadow_stats_if_enabled(self);
    kernel_lock_acquire(task, KSYS_LOCK_ALL);
    kernel_ptable_begin_exit(&worker.instance.local.processes, self->process.pid);
    guest_fd_table_close_all(&self->files);
    windows_record_exit_usage(&self->process);
    kernel_lock_release(task);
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
    int alone = ends_alone(self);
    kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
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
    x86_shadow_thread_exit(&thread->shadow); // the engine lists it no more
    CloseHandle(thread->host); // out of the thread list and the registry: no kick uses it any more
    if (thread != &self->main_thread) free(thread); // a process's first thread is the process's
    if (!left) end_alone_process(self);
    _endthreadex(status);
    abort(); // _endthreadex does not return
}

// Whether munmap ends the thread: musl's __unmapself unmaps the thread's own stack, then issues
// exit(0) without touching it.
static int unmap_exits_thread(const GuestMemory *memory, const GuestSyscall *call, const GuestContext *regs) {
    static const unsigned char tail[] = {0x48, 0x31, 0xff, 0xb8, 0x3c, 0, 0, 0, 0x0f, 0x05};
    size_t mask = memory->page_size - 1;
    size_t size = (call->args[1] + mask) & ~mask;
    return regs->rsp - call->args[0] < size && mapped(memory, regs->rip, sizeof(tail), GUEST_READ | GUEST_EXEC) &&
           !memcmp(guest_memory_data(memory, regs->rip), tail, sizeof(tail));
}

// The active thread's system call, the guest's registers at it (after the instruction) in
// `regs`. core/ ends it (kernel_syscall_exit): the result, a restart, signal handlers; the thread
// stays at its end while the process is frozen (kernel_signal_park). Returns 1
// when execve replaced the program, whose registers the engine's state now holds instead.
static int handle_syscall(GuestContext *regs) {
    KernelTask *task = &active->guest.task;
    guest_vdso_clock_tick(); // the vDSO's clocks kept current, before the call takes any lock
    GuestSyscall call = {
        .number = regs->rax,
        .args = {regs->rdi, regs->rsi, regs->rdx, regs->r10, regs->r8, regs->r9},
        .regs = regs,
    };
    // core takes the locks of the call's class and returns with them held (core/event/kernel_lock.h). A
    // vfork child's exit holds them all: it ends in the table, and the thread is the parent's again.
    GuestSyscallResult result = linux_x86_64_syscall(task, host_of(task), &call);
    const GuestMemory *memory = task->process->memory;
    if (call.number == 11 && result.value == 0 && !result.seccomp_blocked && unmap_exits_thread(memory, &call, regs))
        result.exited = GUEST_EXIT_THREAD;
    if (result.exited && kernel_vfork_active(task->process))
        result = (GuestSyscallResult){.value = end_vfork(task, (int32_t)(((uint32_t)result.value & 0xff) << 8))};
    if (worker.trace) {
        const char *origin =
            guest_vdso_trap(worker_process(task->process)->image.vdso, GUEST_X86_64, regs->rip - 2) ? " [vDSO]" : "";
        fprintf(stderr, "linux syscall %llu(%#llx,%#llx,%#llx,%#llx,%#llx,%#llx) = %lld%s\n",
                (unsigned long long)call.number, (unsigned long long)call.args[0],
                (unsigned long long)call.args[1], (unsigned long long)call.args[2],
                (unsigned long long)call.args[3], (unsigned long long)call.args[4],
                (unsigned long long)call.args[5], (long long)result.value, origin);
    }
    int replaced = call.number == 59 && result.value == 0 && !result.seccomp_blocked;
    if (!result.exited && !replaced && kernel_syscall_exit(task, call.number, result.value)) {
        if (kernel_vfork_killed(task->process)) end_killed_vfork(task, regs);
        kernel_signal_park(task, regs); // the process is frozen (kernel_signal_freeze)
        // A signal's default action ended this guest process alone (kernel_process_end_apply).
        if (task->exiting) result = (GuestSyscallResult){.exited = GUEST_EXIT_THREAD};
    }
    if (result.exited == GUEST_EXIT_PROCESS && ends_alone(worker_process(task->process))) {
        // exit_group of a guest process that ends alone: its other threads end as they reach the
        // kernel, and this one now. The call holds the SIGNAL class's locks.
        kernel_process_end_request(task->process, (int32_t)(((uint32_t)result.value & 0xff) << 8));
        kernel_process_end_apply(task->process);
        result.exited = GUEST_EXIT_THREAD;
    }
    kernel_lock_release(task);
    if (result.exited == GUEST_EXIT_PROCESS) exit_process(task, (unsigned)result.value);
    if (result.exited == GUEST_EXIT_THREAD) exit_guest_thread((UINT)result.value);
    return replaced;
}

uintptr_t x86_shadow_host_syscall(X86ThreadState *state, uint64_t next_rip) {
    state->saved_rip = next_rip;
    active->fs_base = state->fs_base; // the engine's (a guest load of FS changes it)
    GuestContext regs;
    x86_shadow_save_context(&regs, state);
    if (!handle_syscall(&regs)) x86_shadow_load_context(state, &regs);
    return x86_shadow_continue(state);
}

// The root and its first thread, as a guest program starts (start_guest) or a fork child
// (windows_run_fork) does: self->process is filled in, and its locks start here, in fine mode
// (core/event/kernel_lock.h). The thread's registers are its caller's to set; the dispatch stack is on
// the caller's frame, which never returns.
static int open_process(WorkerProcess *self, unsigned char *dispatch_end) {
    kernel_locks_init(&self->process.locks, KERNEL_LOCKS_FINE);
    if (windows_signals_init(&self->process, &kernel_block_hooks, start_exec)) return reject("cannot set up signals");
    SetUnhandledExceptionFilter(unhandled_exception);
    active = &self->main_thread;
    windows_threads_start(&active->guest, &self->process);
    kernel_task_link(&active->guest.task);
    set_dispatch_stack(active, dispatch_end);
    windows_instance_receive(&worker.instance, &self->process); // what was sent meanwhile too
    return 0;
}

// The engine of `self`'s memory: one a process that ended closed (x86_shadow_rebind), or a new one,
// which the root's is, with the instance's shared banks (shared_banks; a view of them for the others
// is not there yet, refactor/22-single-process.md, section 16). 0, or -1.
static int open_engine(WorkerProcess *self) {
    const GuestWindow *window = self->image.memory.window;
    AcquireSRWLockExclusive(&worker.engines_lock);
    WindowsEngine *engine = worker.engines;
    while (engine && !engine->closed) engine = engine->next;
    // A closed engine nothing uses any more (close_engine waits for that before x86_shadow_close).
    if (engine) {
        x86_shadow_rebind(engine->shadow, &self->image.memory, window ? window : &(GuestWindow){0});
        engine->process = self;
        engine->closing = engine->closed = 0;
    }
    ReleaseSRWLockExclusive(&worker.engines_lock);
    if (!engine) {
        if (!(engine = calloc(1, sizeof(*engine)))) return -1;
        engine->process = self;
        const X86ShadowHost shadow_host = {
            .memory = &self->image.memory,
            .allocate_code = shadow_allocate_code,
            .release_code = shadow_release_code,
            .allocate_tables = shadow_allocate_tables,
            .clear_tables = shadow_clear_tables,
            .commit_code = shadow_commit_code,
            .writable_code = shadow_writable_code,
            .context = engine, // the process whose memory it is (engine_process)
            .protect_page = shadow_protect_page,
            .lock_memory = shadow_lock_memory,
            .unlock_memory = shadow_unlock_memory,
            .try_lock_memory = shadow_try_lock_memory,
            .fault = shadow_fault,
            .safe_point = shadow_safe_point,
            .kick = shadow_kick,
            .pause_thread = shadow_pause_thread,
            .resume_thread = shadow_resume_thread,
            .paused_registers = shadow_paused_registers,
            .set_paused_registers = shadow_set_paused_registers,
            // Windows dispatches exceptions on the thread's stack (Wine below the red zone).
            .frames_on_stack = 1,
            .poll_safe_points = 1, // in blocks of code that changes (the rest is diverted)
            // A guest window's (open_window): its code, the RSP of its threads, its faults.
            .window = window ? *window : (GuestWindow){0},
            .window_slot = window_slot(),
            .window_reg = window_reg,
            .policy = worker.policy,
            .insn = {.random = windows_get_random},
            .trace = worker.trace,
            .shared = self == worker.root ? shared_banks() : NULL,
        };
        if (!(engine->shadow = x86_shadow_init(&shadow_host))) {
            free(engine);
            return -1;
        }
        AcquireSRWLockExclusive(&worker.engines_lock);
        WindowsEngine **link = &worker.engines;
        while (*link) link = &(*link)->next;
        __atomic_store_n(link, engine, __ATOMIC_RELEASE); // the diverter walks the list without the lock
        ReleaseSRWLockExclusive(&worker.engines_lock);
    }
    self->engine = engine;
    return 0;
}

// `self` ended: its engine drops what it made of it (x86_shadow_close), for the next process to take,
// once no pass of the diverter works in it any more (use_engine). It has no threads left, which a
// pass might wait for.
static void close_engine(WorkerProcess *self) {
    WindowsEngine *engine = self->engine;
    if (!engine) return;
    AcquireSRWLockExclusive(&worker.engines_lock);
    engine->closing = 1;
    ReleaseSRWLockExclusive(&worker.engines_lock);
    while (__atomic_load_n(&engine->using, __ATOMIC_ACQUIRE)) SwitchToThread();
    x86_shadow_close(engine->shadow);
    AcquireSRWLockExclusive(&worker.engines_lock);
    engine->process = NULL;
    engine->closed = 1;
    ReleaseSRWLockExclusive(&worker.engines_lock);
    self->engine = NULL;
}

// Starts the root's engine, and what every engine of the host process has: the diverter, the
// exception handler, the kicks. 0, or the worker's failure.
static int start_engine(WorkerProcess *self) {
    if (open_engine(self)) return reject("cannot initialize x86-64 shadow engine");
    diverter_wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    HANDLE diverter = diverter_wake ? CreateThread(NULL, 64 * 1024, divert_threads, NULL, 0, NULL) : NULL;
    if (!diverter) return reject("cannot start the thread that diverts guest threads");
    CloseHandle(diverter);
    if (!AddVectoredExceptionHandler(1, shadow_exception))
        return reject("cannot register the guest exception handler");
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &active->host,
                         THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT, FALSE, 0))
        return reject("cannot open the guest's first thread");
    windows_threads_set_kick(kick_thread);
    return 0;
}

// Runs the guest on the first thread, from the registers it was given. Returns only if it cannot.
static int enter_guest(void) {
    window_thread(active_process(), &active->shadow);
    active->shadow.task = engine_task(active);
    uintptr_t shadow_pc = x86_shadow_continue(&active->shadow);
    x86_64_shadow_enter_asm(&active->shadow, shadow_pc);
    return reject("guest context did not take control");
}

// ---- Snapshots (core/snapshot/snapshot.h, refactor/11-snapshot.md) ----------------------------------------
//
// Taking one: the control channel (host/win32/control.h, `vmia run --name NAME`) asks for it;
// core freezes every guest thread where it reaches the kernel (kernel_snapshot_take: the threads
// park in handle_syscall and shadow_safe_point) and writes the snapshot, which goes back to the
// client through the pipe; then the threads go on, or the process ends. Restoring one: `vmia
// restore FILE` continues a process this worker or the Linux worker froze, with its pid and
// tids, and with this worker's standard streams, mounts (`--root HOST_DIR` for a root that was a
// host directory, `--remap`) and CPU in place of the ones it was taken with. Both need the shadow
// engine, which steers a thread running guest code to a safe point and starts one at any
// instruction. What is not the engine's, the channel and reading the snapshot, is shared with the
// ARM64 worker (host/win32/snapshot.h).

static WindowsThread *thread_of(KernelTask *task) {
    WindowsGuestThread *guest = (WindowsGuestThread *)((char *)task - offsetof(WindowsGuestThread, task));
    return (WindowsThread *)((char *)guest - offsetof(WindowsThread, guest));
}

static void thread_state(void *host, KernelTask *task, KernelSnapshotThread *out) {
    (void)host;
    WindowsThread *thread = thread_of(task);
    out->tls = thread->fs_base;
    out->gs_base = thread->shadow.gs_base; // the engine's: the thread is stopped
    out->clear_child_tid = thread->guest.clear_tid;
}

// WindowsSnapshotProcess.busy: a snapshot holds one guest process, the root, and its host process
// has others beside it.
static const char *snapshot_busy(void) {
    return worker.multi && kernel_process_set_count(&worker.inprocess_storage.set) > 1
               ? "the instance has another process in its host process"
               : NULL;
}

// The root as its snapshots see it, which a restore fills.
static WindowsSnapshotProcess snapshot_process;

static const WindowsSnapshotProcess *snapshot_of(WorkerProcess *self) {
    snapshot_process = (WindowsSnapshotProcess){
        .process = &self->process, .files = &self->kernel_files, .image = &self->image,
        .proc = &worker.mounts.vfs.proc, .program = &self->program, .cpu = &worker.cpu, .isa = &worker.policy.isa,
        .thread_state = thread_state, .busy = snapshot_busy};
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
// Mirror: worker/win32_aarch64.c:restore_thread
static int restore_thread(KernelSnapshotRestore *restore, const KernelSnapshotThreadRecord *record, KernelTask **task) {
    (void)restore;
    if (record->tls >= MM_ARENA_END || record->gs_base >= MM_ARENA_END) return -LINUX_EINVAL;
    int first = !restoring.count;
    WindowsThread *thread = first ? &worker.root->main_thread : calloc(1, sizeof(*thread));
    if (!thread) return -LINUX_ENOMEM;
    if (!first && !(thread->ready = CreateEventW(NULL, FALSE, FALSE, NULL))) {
        free(thread);
        return -LINUX_ENOMEM;
    }
    if (kernel_snapshot_threads_add(&restoring, thread, record)) {
        if (!first) {
            CloseHandle(thread->ready);
            free(thread);
        }
        return -LINUX_ENOMEM;
    }
    if (first) {
        windows_threads_start(&thread->guest, &worker.root->process);
        thread->guest.tid = record->tid; // the process's first thread may have ended before
    } else {
        windows_thread_add(&thread->guest, &worker.root->main_thread.guest, record->tid);
    }
    thread->fs_base = record->tls;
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
// Mirror: worker/win32_aarch64.c:restore_guest
static int restore_guest(WorkerProcess *self, const WindowsWorkerOptions *options) {
    _Alignas(16) unsigned char dispatch_stack[DISPATCH_STACK_BYTES];
    self->process = (KernelProcess){.machine = GUEST_X86_64, .abi = &guest_abi_x86_64, .memory = &self->image.memory,
                                    .guest_host = &self->host};
    // The process table comes from the snapshot: the process keeps its pid, its threads their tids.
    const WindowsInstanceMember member = {
        .process = &self->process, .memory = &self->image.memory, .futex = &self->futex,
        .futex_words = &self->futex_words, .mounts = &worker.mounts};
    if (windows_instance_open(&worker.instance, options->instance, options->broker, &member, &kernel_block_hooks))
        return reject("cannot set up the process's instance");
    // A snapshot keeps no published ports: the restore publishes what its command line names.
    const char *ports = publish_ports(options);
    if (ports) return reject(ports);
    const WindowsSnapshotProcess *process = snapshot_of(self);
    if (windows_snapshot_join(options->instance, process, options->control != INVALID_HANDLE_VALUE))
        return reject("cannot join the session checkpoint coordinator");
    kernel_locks_init(&self->process.locks, KERNEL_LOCKS_FINE);
    if (windows_signals_init(&self->process, &kernel_block_hooks, start_exec)) return reject("cannot set up signals");
    char message[320];
    GuestIsaPolicy isa;
    setup_vdso_clock(); // the restore keeps the snapshot's page again (core/snapshot/snapshot.c)
    const char *failure = windows_snapshot_restore_member(options->snapshot, options->snapshot_index, process,
                                                          options->start.remap, &x86_isa_translator, restore_thread, &restoring,
                                                          &isa, message, sizeof(message));
    if (failure) return reject(failure);
    x86_insn_policy_set_cpu(&worker.policy, &worker.cpu, &isa);
    WindowsThread *main_thread = &self->main_thread;
    active = main_thread;
    int error = start_engine(self);
    if (error) return error;
    // Each thread takes its registers, now that the engine knows the CPU's vector state.
    for (size_t index = 0; index < restoring.count; ++index) {
        WindowsThread *thread = restoring.threads[index].thread;
        if (x86_shadow_thread_restore(self->engine->shadow, &thread->shadow, NULL, restoring.threads[index].regs,
                                      restoring.threads[index].regs_size, thread->fs_base))
            return reject("cannot restore the snapshot: a thread's registers do not fit this CPU");
        thread->shadow.gs_base = restoring.threads[index].gs_base;
    }
    set_dispatch_stack(main_thread, dispatch_stack + sizeof(dispatch_stack));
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

// Builds self->program, prepared, as the process's first program: the guest's stack, and the
// program's image on it. The stack is memory of its own, which a fork child can have at the same
// address: the Windows thread's stack is where the child's own thread stack is. It is the first
// guest memory, which the layout (core/mm/mm.h) puts at the top of the arena. 0 or a negative errno.
static int build_first_program(WorkerProcess *self, GuestAddress *entry, GuestAddress *sp) {
    GuestMemory *memory = &self->image.memory;
    unsigned char *guest_stack =
        windows_guest_alloc(memory, 0, GUEST_STACK_BYTES, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!guest_stack) return -LINUX_ENOMEM;
    memory->stack = (GuestRegion){.start = {(uintptr_t)guest_stack}, .size = GUEST_STACK_BYTES, .permissions = GUEST_READ | GUEST_WRITE};
    // A guest address: in a guest window guest_memory_data has the host's.
    return windows_image_build(&loader, &self->program, &self->image,
                               guest_memory_data(memory, (uintptr_t)guest_stack), entry, sp);
}

// Several guest processes in this host process (worker.multi): with a guest window, unless
// --debug window-fork=host asks for the host's fork, the root is the first of them, and a default
// action ends any other alone.
static void start_inprocess(WorkerProcess *self) {
    worker.multi = self->image.memory.window && !worker.fork_host;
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
    return enter_guest();
}

// Runs self->program, prepared, as the first program of the first process of the instance
// `options` name. Returns only if it cannot.
static int start_guest(WorkerProcess *self, const WindowsWorkerOptions *options) {
    _Alignas(16) unsigned char dispatch_stack[DISPATCH_STACK_BYTES];
    GuestAddress entry, sp;
    self->process = (KernelProcess){.machine = GUEST_X86_64, .abi = &guest_abi_x86_64, .memory = &self->image.memory,
                                    .guest_host = &self->host};
    if (kernel_signal_set_cpu(&self->process, &worker.cpu)) return reject("the guest's CPU has no signal frame layout");
    // The instance first: its processes share the program's image (core/task/image.h), and the
    // translations of its code, in banks this process makes (shared_banks).
    if (join_instance(self, options->instance, options->broker, 0)) return reject("cannot set up the process's instance");
    const char *ports = publish_ports(options); // before the program, and so before any fork
    if (ports) return reject(ports);
    worker.share = WORKER_SHARE_CREATE;
    int error = build_first_program(self, &entry, &sp);
    if (error == -LINUX_ENOMEM) {
        if (!self->image.memory.stack.size) return reject("cannot allocate the guest stack");
        if (self->program.image.fixed)
            return reject("cannot allocate the fixed-address ELF image; try a PIE build");
        return reject("cannot allocate memory for the x86-64 ELF image");
    }
    if (error == -LINUX_E2BIG) return reject("guest arguments exceed stack capacity");
    if (error) return reject("cannot load the program into the x86-64 guest");
    if ((error = open_process(self, dispatch_stack + sizeof(dispatch_stack)))) return error;
    windows_worker_ready(options->ready);
    return run_first_program(self, entry, sp, options->control);
}

// A clean worker that HostProc.start_exec started: the vfork child of the exec record, which this
// process is, runs the record's program as its first. Past the point of no return, a failure ends
// it with SIGSEGV, as Linux's execve. Returns only if it cannot start.
static int start_record(WorkerProcess *self, WindowsSnapshotView *view, unsigned char *dispatch_end) {
    size_t size;
    const ForkProcess *process = windows_snapshot_find(view, PART_PROCESS, &size);
    if (!process || size != sizeof(*process)) return reject("exec record without its process");
    const char *failure = restore_worker(self, view, process);
    if (failure) return reject(failure);
    int error = open_process(self, dispatch_end);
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
    if (!error) error = kernel_program_prepare(&self->kernel_files, GUEST_X86_64, &self->program);
    GuestAddress entry, sp;
    kernel_current = task; // the credentials and AT_SECURE the auxiliary vector shows
    if (!error) error = build_first_program(self, &entry, &sp);
    kernel_current = NULL;
    if (error) crash(windows_signal_exit_code(KERNEL_SIGSEGV));
    kernel_program_show(&worker.mounts.vfs, &self->program);
    windows_snapshot_close(view);
    return run_first_program(self, entry, sp, INVALID_HANDLE_VALUE);
}

// A clean worker that vmia exec started (spawn_outside): guest process process->pid, which has no
// parent in the instance, runs the request's program as its first, with its standard handles, the
// client's, as descriptors 0, 1 and 2; the request's credentials, directory and program are core's
// to take (kernel_process_enter_outside). What stops it from running the program it says on its
// standard error, the client's, and it ends with status 125, as a first process does. Returns only
// if it cannot start.
static int start_outside(WorkerProcess *self, WindowsSnapshotView *view, unsigned char *dispatch_end) {
    size_t size;
    const ForkProcess *process = windows_snapshot_find(view, PART_PROCESS, &size);
    if (!process || size != sizeof(*process)) return reject("exec request without its process");
    const char *failure = restore_worker(self, view, process);
    if (failure) return reject(failure);
    int error = open_process(self, dispatch_end);
    if (error) return error;
    KernelTask *task = &active->guest.task;
    if (windows_files_install_standard(&self->files, &kernel_block_hooks))
        return reject("cannot install the standard streams");
    kernel_files_after_fork(&self->kernel_files, 1);
    const void *request = windows_snapshot_find(view, PART_REQUEST, &size);
    ControlExec exec;
    if (!request || kernel_control_exec_decode(request, size, &exec)) return reject("the request is not one");
    char what[KERNEL_PATH_MAX + 16];
    error = kernel_process_enter_outside(task, &self->kernel_files, &exec, &self->program.exec, what, sizeof(what));
    if (!error) snprintf(what, sizeof(what), "cannot run %s", exec.argv[0]);
    GuestAddress entry, sp;
    kernel_current = task; // the credentials that prepare the program, and AT_SECURE with them
    if (!error) error = kernel_program_prepare(&self->kernel_files, GUEST_X86_64, &self->program);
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
    kernel_program_show(&worker.mounts.vfs, &self->program);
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
    _Alignas(16) unsigned char dispatch_stack[DISPATCH_STACK_BYTES];
    WorkerProcess *self = new_root();
    WindowsSnapshotView view;
    if (windows_snapshot_open(section, &view)) return reject("invalid fork snapshot");
    worker.share = WORKER_SHARE_JOIN; // the instance's banks, where its first process made them
    // The parent's switches, before anything reads one.
    size_t process_size;
    const ForkProcess *settings = windows_snapshot_find(&view, PART_PROCESS, &process_size);
    if (settings && process_size == sizeof(*settings) &&
        set_debug_options(settings->debug, sizeof(settings->debug), settings->debug_count))
        return reject("fork snapshot with malformed debugging switches");
    // The parent's guest window, which its switches name, before the child's memory
    // (host/win32/window_memory.h).
    if (settings && process_size == sizeof(*settings)) {
        const char *window_failure = start_window(self);
        if (window_failure) return reject(window_failure);
    }
    kernel_futex_init(&self->futex);
    const ForkThread *thread;
    const char *failure = windows_image_set_page_size(&self->image, &guest_abi_x86_64);
    if (failure) return reject(failure);
    size_t size;
    if (windows_snapshot_find(&view, PART_REQUEST, &size))
        return start_outside(self, &view, dispatch_stack + sizeof(dispatch_stack));
    if (!windows_snapshot_find(&view, PART_THREAD, &size))
        return start_record(self, &view, dispatch_stack + sizeof(dispatch_stack));
    failure = restore_fork(self, &view, &thread);
    if (failure) return reject(failure);
    int error = open_process(self, dispatch_stack + sizeof(dispatch_stack));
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
    active->fs_base = thread->fs_base;
    if ((error = start_engine(self))) return error;
    GuestContext regs = thread->regs;
    regs.xsave = (unsigned char *)thread->xsave;
    set_entry_state(self, active, (GuestAddress){regs.rip}, (GuestAddress){regs.rsp});
    x86_shadow_load_context(&active->shadow, &regs);
    memcpy(x86_xsave_area(&active->shadow), thread->xsave, X86_XSAVE_BYTES);
    active->shadow.fs_base = thread->fs_base;
    active->shadow.gs_base = thread->gs_base;
    windows_snapshot_close(&view);
    if ((error = start_control(INVALID_HANDLE_VALUE))) return error;
    return enter_guest();
}

int windows_run_worker(const WindowsWorkerOptions *options) {
    int restoring = options->snapshot != INVALID_HANDLE_VALUE;
    if (!restoring && !options->start.argv.count) return reject("worker requires a guest program");
    if (options->instance == INVALID_HANDLE_VALUE || !options->broker) return reject("worker requires its instance");
#ifdef ELF_RUNTIME_ENGINE_TEST
    SetErrorMode(SEM_NOGPFAULTERRORBOX | SEM_FAILCRITICALERRORS);
#endif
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
    linux_trace_set_mask(linux_trace_parse_env(options->start.trace));
    // The instance's identity, which its process table keeps for the processes it starts.
    if (kernel_identity_setup(options->start.user, options->start.allow_setuid ? "1" : NULL))
        return reject("--user takes UID or UID:GID");
    const char *setting_error = windows_instance_configure(&worker.instance, options->start.egress, options->start.dns);
    if (!setting_error) setting_error = configure_engine(options);
    if (setting_error) return reject(setting_error);
    kernel_futex_init(&self->futex);
    const char *page_error = windows_image_set_page_size(&self->image, &guest_abi_x86_64);
    if (page_error) return reject(page_error);
    // --debug window, an experiment off by default (host/win32/window_memory.h): the guest's memory
    // in a guest window, before any of it is mapped. A restored process keeps the host's fork.
    const char *window_failure = start_window(self);
    if (window_failure) return reject(window_failure);
    if (restoring) worker.fork_host = 1;

    const char *failure = windows_mounts_from_options(&worker.mounts, options);
    open_descriptor_table(self);
    if (!failure) failure = mount_file_systems(self);
    if (failure) return reject(failure);
    // The snapshot has the descriptors, the standard streams among them.
    if (restoring) return restore_guest(self, options);
    if (windows_files_install_standard(&self->files, &kernel_block_hooks))
        return reject("cannot duplicate worker standard streams");

    int error = windows_image_open_program(&loader, options, &self->kernel_files, &worker.mounts.vfs,
                                           &self->program);
    if (error) {
        char words[48];
        fprintf(stderr, "vmia: cannot run %s: %s\n", options->start.argv.items[0], windows_image_open_failure(error, words));
        return 125;
    }
    return start_guest(self, options);
}

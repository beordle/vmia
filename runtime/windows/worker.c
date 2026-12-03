#include "worker.h"
#include "memory.h"
#include "broker.h"
#include "fd_events.h"
#include "children.h"
#include "content_cache.h"
#include "control.h"
#include "fork.h"
#include "host_pipe.h"
#include "host_file.h"
#include "image.h"
#include "mounts.h"
#include "signals.h"
#include "threads.h"
#include "win_hal.h"
#include "../abi/cpu_model.h"
#include "../abi/guest_abi.h"
#include "../abi/x86_64/context.h"
#include "../core/abi_wire.h"
#include "../core/clock.h"
#include "../core/cred.h"
#include "../core/epoll.h"
#include "../core/errno_map.h"
#include "../core/exec_hooks.h"
#include "../core/file_io.h"
#include "../core/futex.h"
#include "../core/guest.h"
#include "../core/instance.h"
#include "../core/mm.h"
#include "../core/net/egress.h"
#include "../core/pipe.h"
#include "../core/program.h"
#include "../core/signal.h"
#include "../core/sys_file.h"
#include "../core/sys_process.h"
#include "../core/sys_task.h"
#include "../core/sys_signal.h"
#include "../core/signalfd.h"
#include "../core/snapshot.h"
#include "../core/task.h"
#include "../core/vdso.h"
#include "../core/vfork.h"
#include "../core/vfs.h"
#include "../core/socket.h"

#include <bcrypt.h>
#include <process.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef ELF_RUNTIME_X86_SHADOW
#include "../engine/shadow/x86_64.h"
#else
enum TrapKind {
    TRAP_SYSCALL, TRAP_FS_MOVE, TRAP_FS_ADD, TRAP_FS_SUB, TRAP_FS_CMP, TRAP_FS_XCHG,
    TRAP_FS_MOVHPS, TRAP_FS_MOVUPS, TRAP_FS_TEST, TRAP_FS_INC,
};
enum FsOperands { FS_MEMORY_DESTINATION = 1, FS_IMMEDIATE = 2, FS_HIGH_BYTE = 4 };

typedef struct {
    uint64_t address;
    enum TrapKind kind;
    uint8_t length;
    uint8_t reg;
    uint8_t width;
    uint8_t destination_width;
    int8_t base, index;
    uint8_t scale;
    int32_t displacement;
    uint8_t operands;
    int64_t immediate;
    unsigned char bytes[15];
} TrapSite;

typedef struct {
    const unsigned char *digest;
    const TrapSite *sites;
    size_t count;
    int interpreter;
} RewriteProfile;

#include "static_profile.h"
#endif

enum {
#ifdef ELF_RUNTIME_X86_SHADOW
    GUEST_STACK_BYTES = MM_STACK_BYTES, // in the arena, where core/mm.h's layout puts it
#else
    GUEST_STACK_BYTES = 1 << 20, // in the Windows thread's reserved stack (start_guest)
#endif
    DISPATCH_STACK_BYTES = 1 << 16,
};

typedef struct WindowsThread {
#ifdef ELF_RUNTIME_X86_SHADOW
    _Alignas(16) X86ThreadState shadow;
    // The Windows thread, which a kick suspends to steer it (kick_thread). Set once it exists.
    HANDLE host;
    // Non-zero while the thread is in the worker's own code (a system call, or not started yet):
    // it passes the engine's safe-point check before it runs guest code again.
    volatile LONG in_host;
#else
    CONTEXT saved;
    uintptr_t dispatch_sp;
#endif
    WindowsGuestThread guest;
    uint64_t fs_base;
    HANDLE ready;
    int running;
} WindowsThread;

static _Thread_local WindowsThread *active;
static WindowsThread main_thread;

// A host file the worker was handed for a guest path (--interp, --exec): mounted there by itself
// (core/fs/filemount.h). A sandboxed worker cannot open host paths, only use the handles it gets.

static struct {
    KernelProcess process; // its memory is image.memory
    // The process's instance (core/instance.h): its process table is in a section every worker
    // of the instance maps (windows/children.h), and its broker answers on a pipe
    // (windows/broker.h).
    KernelLocalInstance instance;
    // Where guest network traffic goes (instance.instance.egress), and the setting it was read
    // from, which a fork child reads again.
    KernelEgressConfig egress;
    char *egress_setting;
    char *dns_setting;
    WindowsImage image;
    GuestFdTable files;
    KernelFiles kernel_files; // the mount table, working directory and umask over `files`
    WindowsMounts mounts; // what the guest's file systems are made of; a fork child inherits it
    KernelProgram program; // the program that runs now: /proc/self shows it
    int trace;
    int stats;
    GuestCpuModel cpu; // what the guest is shown of its CPU (configure_engine)
#ifdef ELF_RUNTIME_X86_SHADOW
    // The engine's settings (configure_engine): its mode, and its instruction policy, which shows
    // the guest `cpu` and holds it to its instruction set.
    X86ShadowMode mode;
    X86InsnPolicy policy;
    // The content cache's directory (windows/content_cache.h), which fork children inherit, or
    // INVALID_HANDLE_VALUE.
    HANDLE cache;
    // The code images of the program, its interpreter and the vDSO (core/guest.h), which the AOT
    // engine translated as they started (translate_program) and a fork child loads from the cache.
    // Libraries the guest maps later reach the engine as core/mm.c and windows/image.c map them
    // (ExecHooks.image_mapped).
    GuestCodeImage images[3];
    size_t image_count;
#else
    CONTEXT initial;
#endif
    KernelFutexTable futex;
    KernelFutexWords futex_words; // PI futexes and robust lists: core/'s, waiting in `futex`
} worker;

static int reject(const char *message) {
    fprintf(stderr, "elfrun: %s\n", message);
    return 125;
}

#ifndef ELF_RUNTIME_X86_SHADOW
static const RewriteProfile *find_profile(const unsigned char *data, size_t size) {
    if (size > UINT32_MAX) return NULL;
    BCRYPT_ALG_HANDLE algorithm;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, NULL, 0) < 0) return NULL;
    unsigned char digest[32];
    NTSTATUS status = BCryptHash(algorithm, NULL, 0, (unsigned char *)data, (ULONG)size, digest, sizeof(digest));
    BCryptCloseAlgorithmProvider(algorithm, 0);
    if (status < 0) return NULL;
    for (size_t index = 0; index < sizeof(profiles) / sizeof(profiles[0]); ++index)
        if (!memcmp(digest, profiles[index].digest, sizeof(digest))) return &profiles[index];
    return NULL;
}
#endif

static DWORD protection(unsigned permissions) {
#ifdef ELF_RUNTIME_X86_SHADOW
    return windows_image_data_protection(permissions);
#else
    if (permissions & GUEST_EXEC) return PAGE_EXECUTE_READ;
    if (permissions & GUEST_WRITE) return PAGE_READWRITE;
    if (permissions & GUEST_READ) return PAGE_READONLY;
    return PAGE_NOACCESS;
#endif
}

#ifndef ELF_RUNTIME_X86_SHADOW
// WindowsLoader.accept: a file a rewrite profile describes; a program's interpreter must be one
// profiled as an interpreter.
static const void *accept_profiled(const unsigned char *data, size_t size, int interpreter) {
    const RewriteProfile *profile = find_profile(data, size);
    return profile && (!interpreter || profile->interpreter) ? profile : NULL;
}

// WindowsLoader.rewrite: each site the profile lists, in address order, becomes ud2, which
// handle_trap emulates. Fails when the bytes at a site are not the profile's.
static int rewrite_traps(const void *accepted, const ElfImage *plan, unsigned char *contents, uint64_t low) {
    const RewriteProfile *profile = accepted;
    size_t patched = 0;
    for (size_t i = 0; i < plan->region_count; ++i) {
        GuestRegion region = plan->regions[i];
        if (!(region.permissions & GUEST_EXEC)) continue;
        uint64_t address = region.start.value;
        size_t size = (size_t)plan->file_segments[i].size;
        unsigned char *segment = contents + (address - low);
        for (; patched < profile->count; ++patched) {
            const TrapSite *trap = &profile->sites[patched];
            uint64_t site = trap->address;
            if (site >= address + size) break;
            if (site < address || address + size - site < trap->length) return -1;
            unsigned char *instruction = segment + (site - address);
            if (memcmp(instruction, trap->bytes, trap->length)) return -1;
            instruction[0] = 0x0f;
            instruction[1] = 0x0b; // ud2
        }
    }
    return patched == profile->count ? 0 : -1;
}
#endif

// How this worker loads programs (windows/image.h). The shadow engine translates every guest page
// and recognizes syscall itself; the trap rewriter runs guest code natively, its system calls
// rewritten to a faulting ud2.
static const WindowsLoader loader = {
    .machine = GUEST_X86_64,
    .cpu = &worker.cpu,
    .protection = protection,
#ifdef ELF_RUNTIME_X86_SHADOW
    .vdso_trap = GUEST_VDSO_X86_SYSCALL,
    .vdso_protection = PAGE_READONLY,
#else
    .vdso_trap = GUEST_VDSO_X86_UD2,
    .vdso_protection = PAGE_EXECUTE_READ,
    .accept = accept_profiled,
    .rewrite = rewrite_traps,
#endif
};

static int mapped(uint64_t address, size_t size, unsigned permissions);

// The process's locks are core's (KernelProcess.locks, fine mode): the dispatcher takes the ones
// each system call's class names, and everything that sleeps lets go of exactly those
// (kernel_block_hooks, kernel_block_begin_current).
static const GuestSockets sockets = {
    .memory = &worker.image.memory, .files = &worker.files,
    .unlock = kernel_block_begin_current, .lock = kernel_block_end_current,
};

#ifdef ELF_RUNTIME_X86_SHADOW
static void set_entry_state(X86ThreadState *state, GuestAddress entry, GuestAddress sp) {
    x86_shadow_thread_init(state, state->dispatch_sp, entry.value, sp.value);
}

// The Win32 side of the shadow engine (engine/shadow/x86_64.h). The TEB is the thread block.
//
// A code bank is a section of the paging file mapped twice, never writable and executable at
// once: where the CPU runs it, its code read-execute and its cells read-write, and elsewhere,
// read-write and never executable, where the engine writes code (shadow_writable_code). The
// section is reserved only (SEC_RESERVE); the engine commits the parts it uses
// (shadow_commit_code), and only those count against the commit limit. A fork starts a new
// process with an engine of its own (windows/fork.c), so a bank is only ever this process's.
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
    // Code banks never go in the arena, which holds guest memory only (core/mm.h): a bank there
    // would move what the layout puts after it, as on Linux, where they stay out of the guest's
    // window (linux/shadow.c). Away from the guest's code, a bank's translations do not reach
    // guest memory relative to their own address, which makes AOT cache entries relocatable.
    if (address && address + size > MM_ARENA && address < MM_ARENA_END) return NULL;
    HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_EXECUTE_READWRITE | SEC_RESERVE,
                                        (DWORD)((uint64_t)size >> 32), (DWORD)size, NULL);
    if (!section) return NULL;
    unsigned char *exec = MapViewOfFileEx(section, FILE_MAP_WRITE | FILE_MAP_EXECUTE, 0, 0, size, (void *)address);
    unsigned char *write = exec ? MapViewOfFileEx(section, FILE_MAP_WRITE, 0, 0, size, NULL) : NULL;
    CloseHandle(section); // the views keep it
    AcquireSRWLockExclusive(&code_banks.lock);
    int listed = write && code_banks.count < MAX_CODE_BANKS;
    if (listed) {
        size_t index = code_banks.count;
        code_banks.list[index].exec = exec;
        code_banks.list[index].write = write;
        code_banks.list[index].size = size;
        __atomic_store_n(&code_banks.count, index + 1, __ATOMIC_RELEASE);
    }
    ReleaseSRWLockExclusive(&code_banks.lock);
    if (listed) return exec;
    if (write) UnmapViewOfFile(write);
    if (exec) UnmapViewOfFile(exec);
    return NULL;
}

// The bank holding `address`, by its index, or -1. Banks are only ever added.
static long code_bank_of(const void *address) {
    size_t count = __atomic_load_n(&code_banks.count, __ATOMIC_ACQUIRE);
    for (size_t i = 0; i < count; ++i)
        if ((uintptr_t)address - (uintptr_t)code_banks.list[i].exec < code_banks.list[i].size) return (long)i;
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

static unsigned char *shadow_writable_code(void *address, size_t size) {
    (void)size;
    long index = code_bank_of(address);
    if (index < 0) ExitProcess(125);
    return code_banks.list[index].write + ((unsigned char *)address - code_banks.list[index].exec);
}

static void shadow_protect_page(uint64_t page, int writable) {
    DWORD old;
    VirtualProtect((void *)(uintptr_t)page, 4096, writable ? PAGE_READWRITE : PAGE_READONLY, &old);
}

// The engine translates guest code under the address space's lock, read side: the lock the
// dispatcher holds for writing while a system call changes the address space.
static void shadow_lock_memory(void) { kernel_rwlock_read_lock(&worker.process.locks.mm); }
static void shadow_unlock_memory(void) { kernel_rwlock_read_unlock(&worker.process.locks.mm); }

static _Noreturn void shadow_fault(uint64_t guest_rip, X86ShadowFault fault) {
    (void)guest_rip;
    // The exit statuses of the signals Linux would kill the process with.
    ExitProcess(fault == X86_SHADOW_FAULT_INTERNAL ? 125 : fault == X86_SHADOW_FAULT_ILLEGAL ? 132 : 139);
}

// ---- Faults, traps and kicks of guest threads --------------------------------------------------
//
// What Linux's host signals do on the Linux worker (linux/shadow.c), a vectored exception handler
// does here: a write to a watched code page makes it writable again (x86_shadow_write_fault); a
// single-step trap is a step toward a safe point (x86_shadow_steer); any other exception of
// translated code is the guest's, which the worker only translates into the processor's exception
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
// A kick (kick_thread) is SuspendThread, GetThreadContext, x86_shadow_steer and SetThreadContext:
// Windows' own way to interrupt a thread wherever it runs, which wine implements with a host
// signal as Linux's worker does. A cooperative flag checked at block entries and back edges would
// cost every guest loop a memory load and is left out for that.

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

// Whether that changed anything, which only steering does: RIP, RSP, RBX and RFLAGS.
static int set_host_registers(CONTEXT *context, const GuestContext *regs) {
    int changed = context->Rip != regs->rip || context->Rsp != regs->rsp || context->Rbx != regs->rbx ||
                  context->EFlags != (DWORD)regs->rflags;
    context->R8 = regs->r8, context->R9 = regs->r9, context->R10 = regs->r10, context->R11 = regs->r11;
    context->R12 = regs->r12, context->R13 = regs->r13, context->R14 = regs->r14, context->R15 = regs->r15;
    context->Rdi = regs->rdi, context->Rsi = regs->rsi, context->Rbp = regs->rbp, context->Rbx = regs->rbx;
    context->Rdx = regs->rdx, context->Rax = regs->rax, context->Rcx = regs->rcx, context->Rsp = regs->rsp;
    context->Rip = regs->rip;
    context->EFlags = (DWORD)regs->rflags;
    return changed;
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
        *exception = (X86Exception){.kind = X86_EXCEPTION_PAGE_FAULT, .address = information[1],
                                    .unbacked = record->ExceptionCode == EXCEPTION_IN_PAGE_ERROR};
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

static LONG WINAPI shadow_exception(EXCEPTION_POINTERS *pointers) {
    const EXCEPTION_RECORD *record = pointers->ExceptionRecord;
    CONTEXT *context = pointers->ContextRecord;
    WindowsThread *thread = active;
    GuestContext regs;
    if (record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && record->NumberParameters >= 2 &&
        record->ExceptionInformation[0] == 1 && x86_shadow_write_fault((uint64_t)record->ExceptionInformation[1])) {
        // A write watch, of any thread: the write is retried on a writable page. A guest thread
        // kicked meanwhile is steered here, as no kick could steer it while it was in this handler.
        if (thread && !thread->in_host && __atomic_load_n(&thread->shadow.safe_point, __ATOMIC_SEQ_CST)) {
            host_registers(&regs, context);
            if (x86_shadow_steer(&thread->shadow, &regs)) set_host_registers(context, &regs);
        }
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (!thread) return EXCEPTION_CONTINUE_SEARCH;
    X86ThreadState *state = &thread->shadow;
    host_registers(&regs, context);
    if (record->ExceptionCode == EXCEPTION_SINGLE_STEP) {
        // A step toward a safe point. The guest itself cannot single-step here: a trap flag it
        // set is dropped.
        if (!x86_shadow_steer(state, &regs)) regs.rflags &= ~(uint64_t)RFLAGS_TF;
        set_host_registers(context, &regs);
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

// X86ShadowHost.safe_point: the thread's pending signals delivered, or the signal of its
// instruction's fault, with its guest registers in `state`, under the delivery lock class
// (KSYS_LOCK_SIGNAL: the memory map for the signal frame, the dispositions); or its end, when
// another thread's execve ends it (kernel_exec_end_threads); or where it stays while its process
// is frozen (kernel_signal_park).
static void shadow_safe_point(X86ThreadState *state, const X86ShadowSignal *signal) {
    KernelTask *task = &active->guest.task;
    // A fault the guest cannot handle: the engine has no guest registers to give its handler.
    if (signal && !signal->precise) worker.process.host->proc->default_action(signal->signal);
    active->fs_base = state->fs_base;
    GuestContext regs;
    x86_shadow_save_context(&regs, state);
    kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
    if (task->exiting) {
        kernel_lock_release(task);
        InterlockedExchange(&active->in_host, 1); // no kick steers it any more
        exit_guest_thread(0);
    }
    task->regs = &regs;
    if (signal) kernel_signal_fault(task, signal->signal, signal->code, signal->address);
    else kernel_signal_deliver(task);
    kernel_signal_park(task, &regs); // the process is frozen (kernel_signal_freeze)
    task->regs = NULL;
    kernel_lock_release(task);
    x86_shadow_load_context(state, &regs);
}

// windows_threads_set_kick: asks the engine for a safe point, then steers the thread toward it
// from where it runs. A thread in the worker's own code checks by itself; one in the exception
// dispatcher or in the engine's C code on its way back into translated code (where
// x86_shadow_steer cannot move it) is tried again until it is back in translated code or has
// taken the safe point.
static void kick_thread(WindowsGuestThread *guest) {
    enum { KICK_ATTEMPTS = 200 };
    WindowsThread *thread = (WindowsThread *)((char *)guest - offsetof(WindowsThread, guest));
    if (thread == active) return; // in a system call: it takes its signals as the call ends
    X86ThreadState *state = &thread->shadow;
    x86_shadow_request_safe_point(state);
    HANDLE host = __atomic_load_n(&thread->host, __ATOMIC_ACQUIRE);
    for (int attempt = 0; host && attempt < KICK_ATTEMPTS; ++attempt) {
        if (thread->in_host || !__atomic_load_n(&state->safe_point, __ATOMIC_SEQ_CST)) return;
        if (SuspendThread(host) == (DWORD)-1) return;
        CONTEXT context = {.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER};
        int steered = 0;
        if (GetThreadContext(host, &context)) { // which waits until the thread is suspended
            GuestContext regs;
            host_registers(&regs, &context);
            steered = x86_shadow_steer(state, &regs);
            if (steered && set_host_registers(&context, &regs)) SetThreadContext(host, &context);
        }
        ResumeThread(host);
        if (steered) return;
        SwitchToThread();
    }
}
#else
static void set_entry_context(CONTEXT *context, GuestAddress entry, GuestAddress sp) {
    *context = worker.initial;
    context->ContextFlags = CONTEXT_FULL;
    context->Rax = context->Rbx = context->Rcx = context->Rdx = 0;
    context->R8 = context->R9 = context->R10 = context->R11 = 0;
    context->R12 = context->R13 = context->R14 = context->R15 = 0;
    context->Rsi = context->Rdi = context->Rbp = 0;
    context->EFlags = 0x202;
    context->Rip = entry.value;
    context->Rsp = sp.value;
}
#endif

static int64_t become_vfork_child(KernelTask *task, uint64_t number);

// execve: everything that can fail is done before the old program goes. Once the program is
// prepared, the process's other threads end (kernel_exec_end_threads), as on Linux, and the
// calling thread, whichever it is, runs the new program as the process's first. When another
// thread's execve ends this one meanwhile, the dispatcher ends it as the call returns.
static int64_t exec_guest(KernelTask *task, const uint64_t args[6]) {
    int vforked = kernel_vfork_active(&worker.process);
    const GuestMemory *memory = &worker.image.memory;
    KernelProgram program = {0};
    int error = kernel_exec_copy(&worker.kernel_files, memory, args[0], args[1], args[2], &program.exec);
    if (!error) error = kernel_program_prepare(&worker.kernel_files, GUEST_X86_64, &program);
    if (!error && vforked) {
        // The vfork child becomes a process of its own, which makes this call again.
        kernel_program_release(&program);
        return become_vfork_child(task, 59);
    }
    // The new image takes the old one's stack, which the other threads must be done with.
    if (!error) error = kernel_exec_end_threads(task);
    WindowsImage candidate;
    GuestAddress entry, sp;
    if (!error) error = windows_image_exec_build(&loader, &program, &worker.image, &candidate, &entry, &sp);
    if (error) {
        kernel_program_release(&program);
        return error;
    }
#ifdef ELF_RUNTIME_X86_SHADOW
    x86_shadow_reset_all();
#endif
    // The point of no return: the robust list goes while the old program's memory is still there.
    kernel_process_exec(task, &program.exec);
    windows_image_exec_commit(&worker.image, &candidate, &worker.program, &program, &worker.mounts.vfs,
                              &worker.files, task);
    active->fs_base = 0;
    active->guest.clear_tid = 0;
#ifdef ELF_RUNTIME_X86_SHADOW
    set_entry_state(&active->shadow, entry, sp);
#else
    set_entry_context(&active->saved, entry, sp);
#endif
    return 0;
}

static int mapped(uint64_t address, size_t size, unsigned permissions) {
    return guest_memory_prefix(&worker.image.memory, (GuestAddress){address}, size, permissions) == size;
}

static int user_base(uint64_t address) {
    return address < UINT64_C(0x0000800000000000);
}

static void set_fs_base(uint64_t base) {
    active->fs_base = base;
#ifdef ELF_RUNTIME_X86_SHADOW
    active->shadow.fs_base = base;
#endif
}

static int arch_prctl(uint64_t code, uint64_t argument) {
    switch (code) {
    case 0x1002: // ARCH_SET_FS
        if (!user_base(argument)) return -1;
        set_fs_base(argument);
        return 0;
    case 0x1003: // ARCH_GET_FS
        if (!mapped(argument, sizeof(active->fs_base), GUEST_WRITE)) return -14;
        memcpy((void *)(uintptr_t)argument, &active->fs_base, sizeof(active->fs_base));
        return 0;
    default:
        return -22;
    }
}

static int64_t futex_guest(const uint64_t args[6]) {
    return kernel_futex_op(&worker.futex, &worker.image.memory, args, &kernel_block_hooks);
}

// ---- Threads and signals (windows/threads.h, windows/signals.h) -----------------------------------

static void set_dispatch_stack(WindowsThread *thread, unsigned char *end) {
#ifdef ELF_RUNTIME_X86_SHADOW
    thread->shadow.dispatch_sp = (void *)(((uintptr_t)end & ~(uintptr_t)15) - 16);
#else
    thread->dispatch_sp = ((uintptr_t)end & ~(uintptr_t)15) - 40;
    *(uintptr_t *)thread->dispatch_sp = 0;
#endif
}

static unsigned __stdcall enter_child(void *argument) {
    WindowsThread *thread = argument;
    _Alignas(16) unsigned char dispatch_stack[DISPATCH_STACK_BYTES];
    set_dispatch_stack(thread, dispatch_stack + sizeof(dispatch_stack));
    if (WaitForSingleObject(thread->ready, INFINITE) != WAIT_OBJECT_0) ExitProcess(125);
    CloseHandle(thread->ready);
    active = thread;
    thread->running = 1;
#ifdef ELF_RUNTIME_X86_SHADOW
    uintptr_t shadow_pc = x86_shadow_lookup_or_translate(thread->shadow.saved_rip);
    InterlockedExchange(&thread->in_host, 0); // the entry passes the safe-point check
    x86_64_shadow_enter_asm(&thread->shadow, shadow_pc);
#else
    RtlRestoreContext(&thread->saved, NULL);
#endif
    ExitProcess(125);
}

// A thread (GUEST_CLONE_THREAD): core/ checked the flags and writes the tid words
// (core/sys_process.h); args are KernelCloneArgs and the table's tid, which is also the host
// identity it returns (the thread registry knows the thread by it).
static int64_t clone_thread(const uint64_t args[6]) {
    enum { SETTLS = KERNEL_CLONE_SETTLS, CHILD_CLEARTID = KERNEL_CLONE_CHILD_CLEARTID };
    uint64_t flags = args[0];
    if (args[1] < 4096 || !mapped(args[1] - 4096, 4096, GUEST_WRITE)) return -14;
    if ((flags & SETTLS) && !user_base(args[4])) return -1;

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
#ifdef ELF_RUNTIME_X86_SHADOW
    // The dispatch stack is the child's own, set when it starts (enter_child).
    x86_shadow_thread_clone(&child->shadow, &active->shadow, NULL, args[1]);
    child->shadow.fs_base = child->fs_base;
    child->in_host = 1;
#else
    child->saved = active->saved;
    child->saved.Rsp = args[1];
    child->saved.Rax = 0;
#endif
    uint32_t tid = windows_thread_add(&child->guest, &active->guest, (uint32_t)args[5]);
    uintptr_t native = _beginthreadex(NULL, 0, enter_child, child, 0, NULL);
    if (!native) {
        windows_thread_remove(&child->guest);
        CloseHandle(ready);
        free(child);
        return -11;
    }
#ifdef ELF_RUNTIME_X86_SHADOW
    __atomic_store_n(&child->host, (HANDLE)native, __ATOMIC_RELEASE); // closed as the thread exits
#else
    CloseHandle((HANDLE)native);
#endif
    kernel_task_link(&child->guest.task); // under clone's locks; it can be interrupted now
    if (!SetEvent(ready)) ExitProcess(125);
    return tid;
}

static int64_t guest_random(const uint64_t args[6]) {
    if (args[2] & ~UINT64_C(7)) return -22;
    size_t size = args[1] > 256 * 1024 ? 256 * 1024 : (size_t)args[1];
    if (!size) return 0;
    size = guest_memory_prefix(&worker.image.memory, (GuestAddress){args[0]}, size, GUEST_WRITE);
    if (!size) return -14;
    if (BCryptGenRandom(NULL, (void *)(uintptr_t)args[0], (ULONG)size, BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
        return -5;
    return size;
}

static int64_t guest_pipe(const uint64_t args[6]) {
    int fds[2];
    if (!mapped(args[0], sizeof(fds), GUEST_WRITE)) return -LINUX_EFAULT;
    int err = windows_pipe_create(&worker.files, args[1], &kernel_block_hooks, fds);
    if (err) return err;
    memcpy((void *)(uintptr_t)args[0], fds, sizeof(fds));
    return 0;
}

static int64_t guest_socketpair(const uint64_t args[6]) {
    enum { LINUX_AF_UNIX = 1, LINUX_SOCK_NONBLOCK = 04000, LINUX_SOCK_CLOEXEC = 02000000 };
    if (args[0] != LINUX_AF_UNIX) return -LINUX_EAFNOSUPPORT;
    if (args[2] != 0) return -LINUX_EPROTONOSUPPORT;
    int fds[2];
    if (!mapped(args[3], sizeof(fds), GUEST_WRITE)) return -LINUX_EFAULT;
    uint64_t open_flags = ((args[1] & LINUX_SOCK_NONBLOCK) ? KOPEN_NONBLOCK : 0) |
                          ((args[1] & LINUX_SOCK_CLOEXEC) ? KOPEN_CLOEXEC : 0);
    int err = kernel_socketpair_create(&worker.files, (int)(args[1] & 0xff), open_flags, fds);
    if (err) return err;
    memcpy((void *)(uintptr_t)args[3], fds, sizeof(fds));
    return 0;
}

static int64_t guest_nanosleep(uint64_t address, uint64_t left) {
    return windows_nanosleep_guest(&worker.image.memory, address, left, &kernel_block_hooks);
}

// ---- Files -------------------------------------------------------------------------------------
//
// The guest's files are on core's mount table (core/fs.h), and core answers every file system
// call (core/sys_file.h): the worker only says what is mounted where.

static int64_t win_vfs_pid(void) { return worker.process.pid; }
static int64_t win_vfs_ppid(void) {
    int32_t parent = kernel_ptable_parent(&worker.instance.processes, worker.process.pid);
    return parent < 0 ? 0 : parent;
}

// The guest's file systems, from the sources in worker.mounts.
static const char *mount_file_systems(void) {
    const char *failure = windows_mounts_mount(&worker.mounts, &worker.kernel_files, &worker.files, GUEST_X86_64,
                                               &worker.image.memory, win_vfs_pid, win_vfs_ppid, &kernel_block_hooks);
    // /proc/net/tcp and udp list the instance's loopback names.
    worker.mounts.vfs.proc.instance = &worker.instance.instance;
    return failure;
}

// The guest's descriptor table, with the worker's standard handles as 0, 1 and 2 unless a fork
// child adopts its parent's.
static void open_descriptor_table(void) {
    guest_fd_table_init(&worker.files);
    windows_events_init_hooks(&worker.files, kernel_block_hooks);
}

// The engine's settings, from the worker's options (--engine, --insn-policy, --cpu), as every
// x86-64 worker of the shadow engine reads them (x86_shadow_configure): its mode, its instruction
// policy, and the CPU the guest is shown (abi/cpu_model.h), which CPUID, XGETBV and the auxiliary
// vector show. A named baseline is also the guest's instruction set, which the engine holds it to
// (arch/x86_64/insn_isa.h). The trap rewriter runs guest code as it is: it has neither modes nor
// policies, and shows only the host's CPU. NULL, or what failed.
static const char *configure_engine(const WindowsWorkerOptions *options) {
#ifdef ELF_RUNTIME_X86_SHADOW
    return x86_shadow_configure(options->engine, options->insn_policy, options->cpu, &worker.mode, &worker.policy,
                                &worker.cpu);
#else
    if (options->engine || options->insn_policy) return "--engine and --insn-policy need the shadow engine (elfrun-shadow)";
    if (options->cpu && guest_cpu_baseline_parse(GUEST_X86_64, options->cpu) != GUEST_CPU_HOST)
        return "a CPU baseline needs the shadow engine (elfrun-shadow)";
    return guest_cpu_model_default(GUEST_X86_64, &worker.cpu) ? "cannot read the host CPU's features" : NULL;
#endif
}

#ifdef ELF_RUNTIME_X86_SHADOW
// The AOT engine's translation of the program that runs now, its interpreter and the vDSO, as they
// start (x86_shadow_translate_image), from the cache when it has them. Called with no lock held: the
// engine takes the address space's. The images stay in worker.images for fork children.
static void translate_program(void) {
    for (size_t index = 0; index < worker.image_count; ++index) guest_code_image_release(&worker.images[index]);
    worker.image_count = 0;
    if (worker.mode != X86_SHADOW_AHEAD_OF_TIME) return;
    const WindowsMappedElf *mapped = worker.image.mapped;
    uint64_t bias = (uintptr_t)mapped[0].base - mapped[0].low;
    uint64_t interpreter_bias = worker.image.mapped_count > 1 ? (uintptr_t)mapped[1].base - mapped[1].low : 0;
    int count = kernel_program_code_images(&worker.program, bias, interpreter_bias, worker.image.memory.page_size,
                                           worker.images);
    if (count < 0) return; // left to be translated on demand
    worker.image_count = (size_t)count;
    if (worker.image.vdso.value)
        guest_vdso_code_image(worker.image.vdso, worker.image.memory.page_size, &worker.images[worker.image_count++]);
    for (size_t index = 0; index < worker.image_count; ++index) x86_shadow_translate_image(&worker.images[index]);
}
#endif

// ---- fork ---------------------------------------------------------------------------------------
//
// A child process is a new worker started from a snapshot of this one (windows/fork.h): the
// guest's memory, the calling thread's registers, the file descriptors that can live in another
// process, the signal dispositions, and what the worker keeps about them. The calling thread is
// the child's only one.

enum {
    PART_PROCESS = 1, PART_THREAD, PART_FILES, PART_ALLOCATIONS, PART_ARGV, PART_EGRESS, PART_BROKER, PART_IMAGES,
    PART_DNS
};

typedef struct {
    int32_t pid;        // the child's guest pid
    uint32_t trace, stats, trace_mask;
    GuestCpuModel cpu;
#ifdef ELF_RUNTIME_X86_SHADOW
    X86InsnPolicy policy;
    uint32_t mode;
    uint64_t cache; // the content cache's directory, inherited
#endif
    uint64_t processes; // the process table's section, inherited (windows/children.h)
    uint64_t brk_start, brk, vdso, vdso_sigreturn;
    int64_t clock_offset; // the instance's (core/clock.h), which a restore may have set
    WindowsMountsRecord mounts;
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
    uint64_t set_tid; // CLONE_CHILD_SETTID: where the child writes its tid, or 0
    uint64_t signal_mask;
    LinuxStackT altstack;
} ForkThread;

typedef struct {
    int32_t fd;
    uint32_t flags; // GUEST_FD_CLOEXEC
    WindowsFileRecord file;
} ForkFile;

// The descriptors that can live in another process, each with an inheritable copy of its handle
// listed in `snapshot`; their copies are closed with `copies` after the child starts.
static int snapshot_files(WindowsSnapshot *snapshot, ForkFile **files, size_t *count) {
    *files = calloc(GUEST_FD_LIMIT, sizeof(**files));
    *count = 0;
    if (!*files) return -LINUX_ENOMEM;
    for (int fd = 0; fd < GUEST_FD_LIMIT; ++fd) {
        const GuestFdResource *resource = guest_fd_get(&worker.files, fd);
        ForkFile *file = &(*files)[*count];
        int inherited = resource ? windows_file_inherit(resource, &file->file) : 0;
        if (inherited <= 0) {
            if (inherited < 0) return inherited;
            continue;
        }
        file->fd = fd;
        file->flags = (uint32_t)guest_fd_get_flags(&worker.files, fd);
        ++*count;
        int error = windows_snapshot_inherit(snapshot, (HANDLE)(uintptr_t)file->file.handle);
        if (error) return error;
    }
    return 0;
}

static void close_file_copies(ForkFile *files, size_t count) {
    for (size_t index = 0; index < count; ++index) CloseHandle((HANDLE)(uintptr_t)files[index].file.handle);
    free(files);
}

#ifdef ELF_RUNTIME_X86_SHADOW
// The program's code images, for the child to load from the cache (adopt_images): each one's
// start, end and entry count, and then its entries. NULL without memory; else free it once the
// child has started.
static uint64_t *image_words(size_t *size) {
    *size = 0;
    for (size_t index = 0; index < worker.image_count; ++index)
        *size += (3 + worker.images[index].entry_count) * sizeof(uint64_t);
    uint64_t *words = malloc(*size ? *size : 1), *at = words;
    if (!words) return NULL;
    for (size_t index = 0; index < worker.image_count; ++index) {
        const GuestCodeImage *image = &worker.images[index];
        *at++ = image->start;
        *at++ = image->end;
        *at++ = image->entry_count;
        memcpy(at, image->entries, image->entry_count * sizeof(uint64_t));
        at += image->entry_count;
    }
    return words;
}

// A fork child's images (image_words), loaded from the cache where the parent, or an earlier
// run, left their translation (x86_shadow_load_image); what is not there is translated on demand.
static void adopt_images(const WindowsSnapshotView *view) {
    size_t size;
    const uint64_t *words = windows_snapshot_find(view, PART_IMAGES, &size);
    size_t count = words ? size / sizeof(uint64_t) : 0;
    size_t limit = sizeof(worker.images) / sizeof(worker.images[0]);
    for (size_t at = 0; worker.image_count < limit && count - at >= 3 && words[at + 2] <= count - at - 3;) {
        size_t entries = (size_t)words[at + 2];
        uint64_t *copy = malloc((entries ? entries : 1) * sizeof(uint64_t));
        if (!copy) break;
        memcpy(copy, words + at + 3, entries * sizeof(uint64_t));
        worker.images[worker.image_count++] =
            (GuestCodeImage){.start = words[at], .end = words[at + 1], .entries = copy, .entry_count = entries};
        at += 3 + entries;
    }
    for (size_t index = 0; index < worker.image_count; ++index) x86_shadow_load_image(&worker.images[index]);
}
#endif

// Starts guest process `pid`, a process that is this one but for its thread: `regs`, its TLS and
// its tid words. Returns its Windows process id, its host identity, or a negative errno.
static int64_t spawn_child(KernelTask *task, int32_t pid, const GuestContext *regs, uint64_t fs_base,
                           uint64_t clear_tid, uint64_t set_tid) {
    if (regs->xsave_size > FORK_XSAVE_BYTES) return -LINUX_ENOSYS;
    static ForkProcess process; // big, and only the forking thread writes it, under KSYS_LOCK_ALL
    process = (ForkProcess){
        .pid = pid, .processes = (uintptr_t)windows_process_table_section(), .trace = (uint32_t)worker.trace,
        .stats = (uint32_t)worker.stats, .cpu = worker.cpu,
#ifdef ELF_RUNTIME_X86_SHADOW
        .policy = worker.policy, .mode = worker.mode, .cache = (uintptr_t)worker.cache,
#endif
        .trace_mask = linux_trace_mask(),
        .brk_start = worker.image.brk_start, .brk = worker.image.brk, .vdso = worker.image.vdso.value,
        .vdso_sigreturn = worker.process.vdso_sigreturn, .clock_offset = kernel_clock_offset_ns(),
        .umask = worker.kernel_files.umask, .mapped_count = worker.image.mapped_count,
    };
    const KernelExec *exec = &worker.program.exec;
    strcpy(process.exec_path, exec->path);
    strcpy(process.program_path, exec->program);
    strcpy(process.cwd, worker.kernel_files.cwd.path);
    for (size_t index = 0; index < worker.image.mapped_count; ++index) {
        const WindowsMappedElf *elf = &worker.image.mapped[index];
        process.mapped[index].base = (uintptr_t)elf->base;
        process.mapped[index].low = elf->low;
        process.mapped[index].size = elf->size;
    }
    memcpy(process.actions, worker.process.actions, sizeof(process.actions));

    static ForkThread thread;
    thread = (ForkThread){.regs = *regs, .fs_base = fs_base, .clear_tid = clear_tid, .set_tid = set_tid,
                          .signal_mask = task->signal_mask, .altstack = task->altstack};
    if (regs->xsave) memcpy(thread.xsave, regs->xsave, regs->xsave_size);
    thread.regs.xsave = NULL;

    size_t allocation_count = windows_allocations_list(worker.image.allocations, NULL, 0);
    WindowsAllocationRecord *allocations = malloc((allocation_count ? allocation_count : 1) * sizeof(*allocations));
    WindowsSnapshot *snapshot = windows_snapshot_new();
    ForkFile *files = NULL;
    size_t file_count = 0;
    size_t argv_size = 0;
    for (size_t index = 0; index < exec->argc; ++index) argv_size += strlen(exec->argv[index]) + 1;
    char *argv = malloc(argv_size ? argv_size : 1);
    int error = !allocations || !snapshot || !argv ? -LINUX_ENOMEM : 0;
    for (size_t index = 0, at = 0; argv && index < exec->argc; ++index) {
        size_t length = strlen(exec->argv[index]) + 1;
        memcpy(argv + at, exec->argv[index], length);
        at += length;
    }
    if (!error) {
        windows_allocations_list(worker.image.allocations, allocations, allocation_count);
        error = snapshot_files(snapshot, &files, &file_count);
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
    if (!error) error = windows_mounts_inherit(&worker.mounts, snapshot, &process.mounts);
    if (!error) error = windows_snapshot_inherit(snapshot, windows_process_table_section());
    if (!error) error = windows_snapshot_add(snapshot, PART_ARGV, argv, argv_size);
    const char *broker = windows_broker_joined();
    if (!error) error = windows_snapshot_add(snapshot, PART_BROKER, broker, strlen(broker) + 1);
    if (!error && worker.egress_setting)
        error = windows_snapshot_add(snapshot, PART_EGRESS, worker.egress_setting, strlen(worker.egress_setting) + 1);
    if (!error && worker.dns_setting)
        error = windows_snapshot_add(snapshot, PART_DNS, worker.dns_setting, strlen(worker.dns_setting) + 1);
#ifdef ELF_RUNTIME_X86_SHADOW
    size_t images_size = 0;
    uint64_t *images = error ? NULL : image_words(&images_size);
    if (!error && !images) error = -LINUX_ENOMEM;
    if (!error && worker.cache != INVALID_HANDLE_VALUE) error = windows_snapshot_inherit(snapshot, worker.cache);
    if (!error && images_size) error = windows_snapshot_add(snapshot, PART_IMAGES, images, images_size);
#endif
    if (!error) error = windows_snapshot_add(snapshot, PART_PROCESS, &process, sizeof(process));
    if (!error) error = windows_snapshot_add(snapshot, PART_THREAD, &thread, sizeof(thread));
    if (!error) error = windows_snapshot_add(snapshot, PART_FILES, files, file_count * sizeof(*files));
    if (!error) error = windows_snapshot_add(snapshot, PART_ALLOCATIONS, allocations,
                                             allocation_count * sizeof(*allocations));
    if (!error) error = windows_snapshot_add_memory(snapshot, &worker.image.memory);
    HANDLE child = NULL, child_thread = NULL;
    int32_t host = 0;
    if (!error) error = windows_snapshot_spawn(snapshot, &child, &child_thread, &host);
    // The child starts suspended, and runs once the table knows its host process: whatever ends
    // it, the broker, which the job tells, reports it (windows/children.h).
    if (!error) {
        kernel_ptable_set_host(&worker.instance.processes, pid, host, 0);
        ResumeThread(child_thread);
        CloseHandle(child_thread);
        CloseHandle(child);
    }
    if (!error) kernel_files_after_fork(&worker.kernel_files, 0);
    if (files) close_file_copies(files, file_count);
    if (process.executable_inherited) CloseHandle((HANDLE)(uintptr_t)process.executable.handle);
    windows_snapshot_free(snapshot);
#ifdef ELF_RUNTIME_X86_SHADOW
    free(images);
#endif
    free(argv);
    free(allocations);
    return error ? error : host;
}

// vfork (core/vfork.h): the child runs in this process until it calls execve or exits; then it
// becomes a process of its own that makes that call again (become_vfork_child), and the thread is
// its parent again. What the parent keeps of the worker's own state; the core keeps the rest.
typedef struct {
    uint64_t fs_base, clear_tid;
    uint32_t umask;
    char cwd[KERNEL_PATH_MAX];
} VforkHost;

static int64_t start_vfork(KernelTask *task, const KernelCloneArgs *request) {
    VforkHost *host = malloc(sizeof(*host));
    if (!host) return -LINUX_ENOMEM;
    *host = (VforkHost){.fs_base = active->fs_base, .clear_tid = active->guest.clear_tid,
                        .umask = worker.kernel_files.umask};
    strcpy(host->cwd, worker.kernel_files.cwd.path);
    int error = kernel_vfork_start(task, &worker.files, host);
    if (error) {
        free(host);
        return error;
    }
    if (request->flags & KERNEL_CLONE_SETTLS) set_fs_base(request->tls);
    active->guest.clear_tid = request->flags & KERNEL_CLONE_CHILD_CLEARTID ? request->child_tid : 0;
    if (request->stack) worker.process.abi->set_stack_pointer(task->regs, request->stack);
    return 0;
}

// The vfork child that runs now makes system call `number`, execve or an exit, in a process of
// its own; the thread is the parent again, with its registers. Returns what the parent's clone
// returns: the child's pid, or a negative errno.
static int64_t become_vfork_child(KernelTask *task, uint64_t number) {
    GuestContext *again = worker.process.abi->context_save(task->regs);
    int64_t pid = -LINUX_ENOMEM;
    if (again) {
        worker.process.abi->syscall_restart(again, number);
        pid = spawn_child(task, worker.process.pid, again, active->fs_base, active->guest.clear_tid, 0);
        free(again);
    }
    VforkHost *host = kernel_vfork_finish(task, &worker.files, &pid);
    if (strcmp(worker.kernel_files.cwd.path, host->cwd)) kernel_files_chdir(&worker.kernel_files, host->cwd);
    worker.kernel_files.umask = host->umask;
    set_fs_base(host->fs_base);
    active->guest.clear_tid = host->clear_tid;
    free(host);
    return pid;
}

// fork (GUEST_FORK): args are KernelCloneArgs and the child's guest pid. Returns the child's host
// identity, or 0 as a vfork child starts.
static int64_t fork_process(KernelTask *task, const uint64_t args[6]) {
    KernelCloneArgs request = {args[0], args[1], args[2], args[3], args[4]};
    GuestContext *regs = task->regs;
    if (!regs) return -LINUX_ENOSYS;
    if ((request.flags & KERNEL_CLONE_SETTLS) && !user_base(request.tls)) return -LINUX_EPERM;
    if (request.flags & KERNEL_CLONE_VM) return start_vfork(task, &request);
    GuestContext child = *regs;
    worker.process.abi->syscall_return(&child, 0);
    if (request.stack) worker.process.abi->set_stack_pointer(&child, request.stack);
    return spawn_child(task, (int32_t)args[5], &child,
                       request.flags & KERNEL_CLONE_SETTLS ? request.tls : active->fs_base,
                       request.flags & KERNEL_CLONE_CHILD_CLEARTID ? request.child_tid : 0,
                       request.flags & KERNEL_CLONE_CHILD_SETTID ? request.child_tid : 0);
}

// Instance.open_handle: a handle is a host file as it is, opened with `kflags`.
static int open_handle(Instance *instance, int64_t handle, uint64_t kflags, GuestFdResource *out) {
    (void)instance;
    return windows_file_open((HANDLE)(uintptr_t)handle, kflags, 0, NULL, &kernel_block_hooks, out);
}

// Gives worker.process, once set, the instance whose table is in `section` and whose broker
// answers at `broker`. Its network traffic goes where worker.egress says, and fake-ip's names go in
// the instance's table, which its processes share.
static int open_instance(void *section, const char *broker) {
    int error = windows_process_table_open(&worker.instance, section, &kernel_block_hooks);
    if (!error) error = windows_broker_join(broker);
    if (error) return error;
    worker.process.instance = &worker.instance.instance;
    kernel_futex_table_words(&worker.futex_words, &worker.futex, &kernel_block_hooks, 1);
    worker.process.futex_words = &worker.futex_words;
    if (kernel_egress_attach(&worker.egress, worker.instance.instance.dns_map)) return -LINUX_EINVAL;
    worker.instance.instance.egress = kernel_egress_of(&worker.egress);
    worker.instance.instance.import_handle = windows_broker_import;
    worker.instance.instance.open_handle = open_handle;
    return 0;
}

// Makes worker.process, once set, a process of that instance: its first process, or fork child
// `pid`. Its first thread is main_thread, whose host identity is its tid.
static int join_instance(void *section, const char *broker, int32_t pid) {
    int error = open_instance(section, broker);
    if (error) return error;
    KernelTask *task = &main_thread.guest.task;
    *task = (KernelTask){.process = &worker.process};
    if (!pid) {
        int32_t host = (int32_t)GetCurrentProcessId();
        if ((error = kernel_process_start(task, host, 0, &worker.program.exec))) return error;
        return kernel_ptable_set_host(&worker.instance.processes, worker.process.pid, host, worker.process.pid);
    }
    kernel_process_forked(task, pid, GetCurrentProcessId(), pid);
    return 0;
}

// Reads the egress setting (core/net/egress.h; NULL: directly) and the DNS rules (core/net/dns.h;
// NULL: none), and keeps both for a fork child. Returns NULL or what is wrong.
static const char *configure_egress(const char *setting, const char *dns) {
    const char *message = kernel_egress_parse(setting, &worker.egress);
    if (!message && setting && !(worker.egress_setting = _strdup(setting))) message = "cannot keep the egress setting";
    unsigned line = 0;
    if (!message && (message = kernel_egress_set_dns(&worker.egress, dns, &line)) && line) {
        static char located[160];
        snprintf(located, sizeof(located), "--dns, line %u: %s", line, message);
        message = located;
    }
    if (!message && dns && !(worker.dns_setting = _strdup(dns))) message = "cannot keep the DNS rules";
    return message;
}

// The fork child's start: everything the snapshot says, put back where it was. Returns only on
// failure, with a message.
static const char *restore_fork(const WindowsSnapshotView *view, const ForkThread **thread) {
    size_t size;
    const ForkProcess *process = windows_snapshot_find(view, PART_PROCESS, &size);
    if (!process || size != sizeof(*process)) return "fork snapshot without its process";
    *thread = windows_snapshot_find(view, PART_THREAD, &size);
    if (!*thread || size != sizeof(**thread)) return "fork snapshot without its thread";
    if (windows_snapshot_restore_memory(view, &worker.image.memory, protection))
        return "an address of the parent is taken in the child";

    worker.trace = (int)process->trace;
    worker.stats = (int)process->stats;
    linux_trace_set_mask(process->trace_mask);
    worker.cpu = process->cpu;
#ifdef ELF_RUNTIME_X86_SHADOW
    worker.policy = process->policy;
    worker.mode = (X86ShadowMode)process->mode;
    worker.cache = process->cache ? (HANDLE)(uintptr_t)process->cache : INVALID_HANDLE_VALUE;
#endif
    worker.image.brk_start = process->brk_start;
    worker.image.brk = process->brk;
    worker.image.vdso = (GuestAddress){process->vdso};
    kernel_clock_set_offset_ns(process->clock_offset);
    worker.image.mapped_count = process->mapped_count;
    for (size_t index = 0; index < process->mapped_count; ++index)
        worker.image.mapped[index] = (WindowsMappedElf){.base = (unsigned char *)(uintptr_t)process->mapped[index].base,
                                                 .low = process->mapped[index].low,
                                                 .size = (size_t)process->mapped[index].size};
    const WindowsAllocationRecord *allocations = windows_snapshot_find(view, PART_ALLOCATIONS, &size);
    if (allocations && windows_allocations_adopt(allocations, size / sizeof(*allocations), &worker.image.memory,
                                                 protection, &worker.image.allocations))
        return "a shared mapping of the parent cannot be mapped in the child";

    open_descriptor_table();
    const ForkFile *files = windows_snapshot_find(view, PART_FILES, &size);
    for (size_t index = 0; files && index < size / sizeof(*files); ++index) {
        GuestFdResource resource;
        if (windows_file_adopt(&files[index].file, &kernel_block_hooks, &resource) ||
            guest_fd_install(&worker.files, files[index].fd, resource, files[index].flags) < 0)
            return "cannot adopt a file descriptor";
    }
    windows_mounts_adopt(&worker.mounts, &process->mounts);
    const char *failure = mount_file_systems();
    if (failure) return failure;
    kernel_files_chdir(&worker.kernel_files, process->cwd);
    worker.kernel_files.umask = process->umask;

    // The program, as /proc/self shows it.
    KernelExec *exec = &worker.program.exec;
    memcpy(exec->path, process->exec_path, sizeof(exec->path));
    memcpy(exec->program, process->program_path, sizeof(exec->program));
    if (process->executable_inherited) {
        GuestFdResource resource;
        if (!windows_file_adopt(&process->executable, &kernel_block_hooks, &resource))
            exec->file = guest_file_create(&worker.files, resource);
    } else {
        kernel_files_open(&worker.kernel_files, exec->program, KOPEN_RDONLY, &exec->file);
    }
    const char *argv = windows_snapshot_find(view, PART_ARGV, &size);
    size_t argc = 0;
    for (size_t at = 0; argv && at < size; at += strlen(argv + at) + 1) ++argc;
    if (!(exec->argv = calloc(argc + 1, sizeof(*exec->argv)))) return "cannot allocate the arguments";
    for (size_t at = 0; exec->argc < argc; at += strlen(argv + at) + 1)
        if (!(exec->argv[exec->argc++] = _strdup(argv + at))) return "cannot allocate the arguments";
    kernel_program_show(&worker.mounts.vfs, &worker.program);

    worker.process = (KernelProcess){.machine = GUEST_X86_64, .abi = &guest_abi_x86_64, .memory = &worker.image.memory,
                                     .vdso_sigreturn = process->vdso_sigreturn};
    if (kernel_signal_set_cpu(&worker.process, &worker.cpu)) return "the fork snapshot's CPU has no signal frame layout";
    memcpy(worker.process.actions, process->actions, sizeof(process->actions));
    const char *egress = windows_snapshot_find(view, PART_EGRESS, &size);
    if (egress && (!size || egress[size - 1])) return "fork snapshot with a malformed egress setting";
    const char *dns = windows_snapshot_find(view, PART_DNS, &size);
    if (dns && (!size || dns[size - 1])) return "fork snapshot with malformed DNS rules";
    if ((failure = configure_egress(egress, dns))) return failure;
    const char *broker = windows_snapshot_find(view, PART_BROKER, &size);
    if (!broker || !size || broker[size - 1]) return "fork snapshot without its broker";
    if (join_instance((HANDLE)(uintptr_t)process->processes, broker, process->pid))
        return "cannot set up the process's instance";
    // The open files learn of the fork once the process is guest process `pid`.
    kernel_files_after_fork(&worker.kernel_files, 1);
    return NULL;
}

// The test-only operation (core/guest.h), in the engine-test build: a descriptor's host handle,
// or one imported from another process of the instance through its broker.
static int64_t test_handle(const uint64_t args[6]) {
#ifdef ELF_RUNTIME_ENGINE_TEST
    if (args[0] == GUEST_TEST_HOST_HANDLE) {
        const GuestFdResource *file = guest_fd_get(&worker.files, (int)args[1]);
        HANDLE handle = file ? windows_file_handle(file) : NULL;
        return handle ? (int64_t)(uintptr_t)handle : -LINUX_EBADF;
    }
    Instance *instance = worker.process.instance;
    int64_t handle;
    int error = instance->import_handle(instance, (int32_t)args[2], (int64_t)args[3], &handle);
    GuestFdResource file;
    if (!error) error = instance->open_handle(instance, handle, KOPEN_RDWR, &file);
    return error ? error : guest_fd_add(&worker.files, file, GUEST_FD_CLOEXEC);
#else
    (void)args;
    return -LINUX_ENOSYS;
#endif
}

static int64_t operation(KernelTask *task, GuestOperation op, const uint64_t args[6]) {
    (void)task; // the calling thread is `active`
    if (op == GUEST_SOCKETPAIR) return guest_socketpair(args);
    if (op == GUEST_SHUTDOWN || op == GUEST_SENDTO || op == GUEST_RECVFROM) {
        const GuestFdResource *fd = guest_fd_get(&worker.files, (int)(uint32_t)args[0]);
        if (fd && windows_events_is_virtual(*fd)) {
            if (op == GUEST_SHUTDOWN)
                return (fd->ops && fd->ops->shutdown) ? fd->ops->shutdown(fd->metadata, (int)args[1]) : -LINUX_ENOTSOCK;
            if (fd->ops && (op == GUEST_SENDTO ? fd->ops->sendto != NULL : fd->ops->recvfrom != NULL))
                return guest_socket_operation(&sockets, op, args);
            int writing = (op == GUEST_SENDTO);
            if (!mapped(args[1], (size_t)args[2], writing ? GUEST_READ : GUEST_WRITE)) return -LINUX_EFAULT;
            int nb_msg = (args[3] & 0x40u) != 0; // MSG_DONTWAIT
            return windows_kernel_fd_rw(&worker.image.memory, *fd, (GuestAddress){args[1]},
                                        (size_t)args[2], writing, nb_msg ? NULL : &kernel_block_hooks);
        }
    }
    if (op >= GUEST_SOCKET && op <= GUEST_RECVMSG) return guest_socket_operation(&sockets, op, args);
    switch (op) {
    case GUEST_PIPE: return guest_pipe(args);
    case GUEST_TIMERFD_CREATE: return kernel_timerfd_create(&worker.files, (int)(uint32_t)args[0], (unsigned)args[1]);
    case GUEST_TIMERFD_SET: return kernel_timerfd_settime_guest(&worker.files, &worker.image.memory, args);
    case GUEST_TIMERFD_GET: return kernel_timerfd_gettime_guest(&worker.files, &worker.image.memory, args);
    case GUEST_FORK: return fork_process(task, args);
    case GUEST_EXECVE: return exec_guest(task, args);
    case GUEST_ARCH_PRCTL: return arch_prctl(args[0], args[1]);
    case GUEST_CLONE_THREAD: return clone_thread(args);
    case GUEST_FUTEX: return futex_guest(args);
    case GUEST_MMAP: return windows_image_mmap(&loader, &worker.image, &worker.files, args);
    case GUEST_MPROTECT:
        return windows_mprotect(&worker.image.memory, &worker.image.allocations, args[0], args[1], args[2]);
    case GUEST_MSYNC: return windows_msync(&worker.image.memory, &worker.image.allocations, args[0], args[1], args[2]);
    // Futex waiters on memory that is unmapped or moved keep waiting until they are woken or time
    // out, as on Linux: the futex table is keyed by address.
    case GUEST_MUNMAP: return windows_munmap(&worker.image.memory, &worker.image.allocations, args[0], args[1]);
    case GUEST_MREMAP: return windows_mremap(&worker.image.memory, &worker.image.allocations, args);
    case GUEST_BRK:
        // The heap starts where the program, the first image mapped, ends; a fork child and a
        // restored process know where.
        return (int64_t)windows_brk(&worker.image.memory, &worker.image.allocations, worker.image.brk_start,
                                    &worker.image.brk, args[0]);
    case GUEST_GETRANDOM: return guest_random(args);
    case GUEST_MADVISE:
        return windows_madvise(&worker.image.memory, &worker.image.allocations, args[0], args[1], args[2]);
    case GUEST_MINCORE: return windows_mincore(&worker.image.memory, args[0], args[1], args[2]);
    case GUEST_CLOCK_GETTIME: case GUEST_CLOCK_GETRES: case GUEST_GETTIMEOFDAY: case GUEST_TIME:
        return linux_clock_operation(&worker.image.memory, op, args, windows_sample_clock);
    case GUEST_NANOSLEEP: return guest_nanosleep(args[0], args[1]);
    case GUEST_CLOCK_NANOSLEEP: return windows_clock_nanosleep_guest(&worker.image.memory, args, &kernel_block_hooks);
    case GUEST_YIELD: SwitchToThread(); return 0;
    case GUEST_TEST_HANDLE: return test_handle(args);
    case GUEST_SET_TID_ADDRESS:
        if (args[0] && ((args[0] & 3) || !mapped(args[0], sizeof(uint32_t), GUEST_WRITE))) return -14;
        active->guest.clear_tid = args[0];
        return 0; // core/ answers with the guest tid
    default:
        return -38;
    }
}

static const GuestHost windows_host = {
    .files = &worker.files, .kernel_files = &worker.kernel_files, .operation = operation,
    .events = &windows_fd_events,
};

static void dump_shadow_stats_if_enabled(void) {
#ifdef ELF_RUNTIME_X86_SHADOW
    if (worker.stats) x86_shadow_print_stats();
#endif
}

// The guest process ends with exit status `status`: the table hears it first (windows/children.h).
// Its files close before that, as Linux closes them before the parent can reap it: a parent's
// wait never returns while the child's file locks, pipe ends or sockets are still open.
static _Noreturn void exit_process(KernelTask *task, unsigned status) {
    dump_shadow_stats_if_enabled();
    kernel_lock_acquire(task, KSYS_LOCK_ALL);
    guest_fd_table_close_all(&worker.files);
    kernel_lock_release(task);
    kernel_process_exit(&worker.process, (int32_t)((status & 0xff) << 8));
    ExitProcess(status);
}

// The calling thread ends; the process with it when it was the last. It leaves the thread list
// (which wakes an execve waiting for it) and the registry together, under the list's locks, which
// also keep guest memory for its tid word.
static _Noreturn void exit_guest_thread(unsigned status) {
    WindowsThread *thread = active;
    KernelTask *task = &thread->guest.task;
    kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
    kernel_task_exit(task); // its robust list first, as Linux's mm_release
    windows_thread_clear_tid(&thread->guest, &worker.futex);
    unsigned left = windows_thread_remove(&thread->guest);
    if (left) kernel_task_unlink(task);
    kernel_lock_release(task);
    if (!left) exit_process(task, status);
    active = NULL;
    if (thread == &main_thread) {
        // The initial guest stack is mapped on this thread until the process ends.
        for (;;) Sleep(INFINITE);
    }
#ifdef ELF_RUNTIME_X86_SHADOW
    CloseHandle(thread->host); // out of the thread list and the registry: no kick uses it any more
#endif
    free(thread);
    _endthreadex(status);
    abort(); // _endthreadex does not return
}

// Whether munmap ends the thread: musl's __unmapself unmaps the thread's own stack, then issues
// exit(0) without touching it.
static int unmap_exits_thread(const GuestSyscall *call, const GuestContext *regs) {
#ifdef ELF_RUNTIME_X86_SHADOW
    static const unsigned char tail[] = {0x48, 0x31, 0xff, 0xb8, 0x3c, 0, 0, 0, 0x0f, 0x05};
#else
    // The rewritten syscall traps (ud2): a second trap would need that stack, so the verified
    // tail ends here.
    static const unsigned char tail[] = {0x48, 0x31, 0xff, 0xb8, 0x3c, 0, 0, 0, 0x0f, 0x0b};
#endif
    size_t mask = worker.image.memory.page_size - 1;
    size_t size = (call->args[1] + mask) & ~mask;
    return regs->rsp - call->args[0] < size && mapped(regs->rip, sizeof(tail), GUEST_READ | GUEST_EXEC) &&
           !memcmp((const void *)(uintptr_t)regs->rip, tail, sizeof(tail));
}

// The active thread's system call, the guest's registers at it (after the instruction) in
// `regs`. core/ ends it (kernel_syscall_exit): the result, a restart, signal handlers; the thread
// stays at its end while the process is frozen (kernel_signal_park). Returns 1
// when execve replaced the program, whose registers the engine's state now holds instead.
static int handle_syscall(GuestContext *regs) {
    KernelTask *task = &active->guest.task;
    GuestSyscall call = {
        .number = regs->rax,
        .args = {regs->rdi, regs->rsi, regs->rdx, regs->r10, regs->r8, regs->r9},
        .regs = regs,
    };
    // core takes the locks of the call's class and returns with them held (core/kernel_lock.h). A
    // vfork child's exit holds them all: it becomes a process of its own (become_vfork_child).
    GuestSyscallResult result = linux_x86_64_syscall(task, &windows_host, &call);
    if (call.number == 11 && result.value == 0 && unmap_exits_thread(&call, regs))
        result.exited = GUEST_EXIT_THREAD;
    if (result.exited && kernel_vfork_active(&worker.process)) // a process only to end with its status
        result = (GuestSyscallResult){.value = become_vfork_child(task, call.number)};
    if (worker.trace) {
        const char *origin = guest_vdso_trap(worker.image.vdso, GUEST_X86_64, regs->rip - 2) ? " [vDSO]" : "";
        fprintf(stderr, "linux syscall %llu(%#llx,%#llx,%#llx,%#llx,%#llx,%#llx) = %lld%s\n",
                (unsigned long long)call.number, (unsigned long long)call.args[0],
                (unsigned long long)call.args[1], (unsigned long long)call.args[2],
                (unsigned long long)call.args[3], (unsigned long long)call.args[4],
                (unsigned long long)call.args[5], (long long)result.value, origin);
    }
    int replaced = call.number == 59 && result.value == 0;
    if (!result.exited && !replaced) {
        kernel_syscall_exit(task, call.number, result.value);
        kernel_signal_park(task, regs); // the process is frozen (kernel_signal_freeze)
    }
    kernel_lock_release(task);
    if (result.exited == GUEST_EXIT_PROCESS) exit_process(task, (unsigned)result.value);
    if (result.exited == GUEST_EXIT_THREAD) exit_guest_thread((UINT)result.value);
    return replaced;
}

#ifdef ELF_RUNTIME_X86_SHADOW
uintptr_t x86_64_shadow_handle_syscall(X86ThreadState *state, uint64_t next_rip) {
    InterlockedExchange(&active->in_host, 1);
    state->saved_rip = next_rip;
    active->fs_base = state->fs_base; // the engine's (a guest load of FS changes it)
    GuestContext regs;
    x86_shadow_save_context(&regs, state);
    if (!handle_syscall(&regs)) x86_shadow_load_context(state, &regs);
    else translate_program(); // execve, which holds the address space's lock, left it to here
    uintptr_t pc = x86_shadow_continue(state);
    // From here the thread is on its way to the safe-point check (x86_64_shadow_restore_check).
    InterlockedExchange(&active->in_host, 0);
    return pc;
}
#else
// The legacy XSAVE area of CONTEXT, with an XSAVE header after it for the signal frame: x87 and
// SSE state only.
enum { CONTEXT_XSAVE_BYTES = 576 };

static void save_context(GuestContext *regs, const CONTEXT *context, unsigned char *xsave) {
    *regs = (GuestContext){
        .r8 = context->R8, .r9 = context->R9, .r10 = context->R10, .r11 = context->R11,
        .r12 = context->R12, .r13 = context->R13, .r14 = context->R14, .r15 = context->R15,
        .rdi = context->Rdi, .rsi = context->Rsi, .rbp = context->Rbp, .rbx = context->Rbx,
        .rdx = context->Rdx, .rax = context->Rax, .rcx = context->Rcx, .rsp = context->Rsp,
        .rip = context->Rip, .rflags = context->EFlags,
        .xsave = xsave, .xsave_size = CONTEXT_XSAVE_BYTES, .xsave_features = 3,
    };
    memset(xsave, 0, CONTEXT_XSAVE_BYTES);
    memcpy(xsave, &context->FltSave, sizeof(context->FltSave));
    xsave[512] = 3; // XSTATE_BV: x87 and SSE
}

static void load_context(CONTEXT *context, const GuestContext *regs) {
    context->R8 = regs->r8, context->R9 = regs->r9, context->R10 = regs->r10, context->R11 = regs->r11;
    context->R12 = regs->r12, context->R13 = regs->r13, context->R14 = regs->r14, context->R15 = regs->r15;
    context->Rdi = regs->rdi, context->Rsi = regs->rsi, context->Rbp = regs->rbp, context->Rbx = regs->rbx;
    context->Rdx = regs->rdx, context->Rax = regs->rax, context->Rcx = regs->rcx, context->Rsp = regs->rsp;
    context->Rip = regs->rip;
    context->EFlags = (DWORD)regs->rflags;
    memcpy(&context->FltSave, regs->xsave, sizeof(context->FltSave));
}

static void dispatch(void) {
    CONTEXT *context = &active->saved;
    _Alignas(64) unsigned char xsave[CONTEXT_XSAVE_BYTES];
    GuestContext regs;
    save_context(&regs, context, xsave);
    if (!handle_syscall(&regs)) load_context(context, &regs);
    active->running = 1;
    RtlRestoreContext(&active->saved, NULL);
    ExitProcess(125);
}

static uint64_t *integer_register(CONTEXT *regs, unsigned index) {
    static const size_t offsets[] = {
        offsetof(CONTEXT, Rax), offsetof(CONTEXT, Rcx), offsetof(CONTEXT, Rdx), offsetof(CONTEXT, Rbx),
        offsetof(CONTEXT, Rsp), offsetof(CONTEXT, Rbp), offsetof(CONTEXT, Rsi), offsetof(CONTEXT, Rdi),
        offsetof(CONTEXT, R8), offsetof(CONTEXT, R9), offsetof(CONTEXT, R10), offsetof(CONTEXT, R11),
        offsetof(CONTEXT, R12), offsetof(CONTEXT, R13), offsetof(CONTEXT, R14), offsetof(CONTEXT, R15),
        offsetof(CONTEXT, Rip),
    };
    return (void *)((unsigned char *)regs + offsets[index]);
}

static void store_register(uint64_t *reg, uint64_t value, unsigned width, int high_byte) {
    if (width == 8) *reg = value;
    else if (width == 4) *reg = (uint32_t)value;
    else memcpy((unsigned char *)reg + high_byte, &value, width);
}

static void emulate_fs(CONTEXT *regs, const TrapSite *trap) {
    uint64_t address = active->fs_base + (uint64_t)(int64_t)trap->displacement;
    if (trap->base >= 0) address += *integer_register(regs, trap->base);
    if (trap->index >= 0) address += *integer_register(regs, trap->index) * trap->scale;
    int writing = trap->operands & FS_MEMORY_DESTINATION;
    int high_byte = !!(trap->operands & FS_HIGH_BYTE);
    unsigned required = writing && trap->kind != TRAP_FS_CMP ? GUEST_WRITE : GUEST_READ;
    if (!user_base(address) || !mapped(address, trap->width, required)) {
        if (worker.trace) fprintf(stderr, "linux invalid FS address %#llx at %#llx\n", address, trap->address);
        ExitProcess(139);
    }
    uint64_t *reg = integer_register(regs, trap->reg);
    void *memory = (void *)(uintptr_t)address;
    if (trap->kind == TRAP_FS_MOVUPS) {
        memcpy(memory, &regs->FltSave.XmmRegisters[trap->reg], trap->width);
        return;
    }
    uint64_t value = 0, operand = high_byte ? *reg >> 8 : *reg;
    if (trap->operands & FS_IMMEDIATE) operand = trap->immediate;
    if (trap->kind == TRAP_FS_XCHG) {
        switch (trap->width) {
        case 1: value = __atomic_exchange_n((uint8_t *)memory, operand, __ATOMIC_SEQ_CST); break;
        case 2: value = __atomic_exchange_n((uint16_t *)memory, operand, __ATOMIC_SEQ_CST); break;
        case 4: value = __atomic_exchange_n((uint32_t *)memory, operand, __ATOMIC_SEQ_CST); break;
        case 8: value = __atomic_exchange_n((uint64_t *)memory, operand, __ATOMIC_SEQ_CST); break;
        }
        store_register(reg, value, trap->width, high_byte);
        return;
    }
    if (trap->kind == TRAP_FS_MOVE && writing) {
        memcpy(memory, &operand, trap->width);
        return;
    }
    memcpy(&value, memory, trap->width);
    if (trap->kind == TRAP_FS_MOVE) {
        store_register(reg, value, trap->destination_width, high_byte);
        return;
    }
    if (trap->kind == TRAP_FS_MOVHPS) {
        regs->FltSave.XmmRegisters[trap->reg].High = value;
        return;
    }
    if (trap->kind == TRAP_FS_TEST) {
        unsigned byte = (uint8_t)(operand & value);
        const DWORD test_flags = 0x8c5; // CF, PF, ZF, SF and OF
        DWORD result_flags = (byte ? 0 : 0x40) | (byte & 0x80) |
                             (__builtin_parity(byte) ? 0 : 0x4);
        regs->EFlags = (regs->EFlags & ~test_flags) | result_flags;
        return;
    }
    uint64_t result = writing ? value : operand;
    uint64_t rhs = writing ? operand : value;
    if (trap->kind == TRAP_FS_INC) rhs = 1;
    uint64_t flags = 0;
#define FS_ARITHMETIC(suffix, part)                                                           \
    if (trap->kind == TRAP_FS_ADD || trap->kind == TRAP_FS_INC)                                 \
        __asm__ volatile("add" suffix " %" part "2, %" part "0; pushfq; popq %1"              \
                         : "+r"(result), "=&r"(flags) : "r"(rhs) : "cc", "memory");          \
    else                                                                                       \
        __asm__ volatile("sub" suffix " %" part "2, %" part "0; pushfq; popq %1"              \
                         : "+r"(result), "=&r"(flags) : "r"(rhs) : "cc", "memory");
    switch (trap->width) {
    case 1: FS_ARITHMETIC("b", "b"); break;
    case 2: FS_ARITHMETIC("w", "w"); break;
    case 4: FS_ARITHMETIC("l", "k"); break;
    case 8: FS_ARITHMETIC("q", "q"); break;
    }
#undef FS_ARITHMETIC
    const DWORD arithmetic_flags = trap->kind == TRAP_FS_INC ? 0x8d4 : 0x8d5;
    regs->EFlags = (regs->EFlags & ~arithmetic_flags) | ((DWORD)flags & arithmetic_flags);
    if (trap->kind != TRAP_FS_CMP) {
        if (writing) memcpy(memory, &result, trap->width);
        else store_register(reg, result, trap->width, high_byte);
    }
}

static const TrapSite *find_trap(uintptr_t pc) {
    static const TrapSite vdso_syscall = {.kind = TRAP_SYSCALL, .length = 2};
    if (guest_vdso_trap(worker.image.vdso, GUEST_X86_64, pc)) return &vdso_syscall;
    for (size_t index = 0; index < worker.image.mapped_count; ++index) {
        const WindowsMappedElf *elf = &worker.image.mapped[index];
        uintptr_t base = (uintptr_t)elf->base;
        if (pc < base || pc - base >= elf->size) continue;
        uint64_t address = pc - base + elf->low;
        const RewriteProfile *profile = elf->accepted; // accept_profiled
        size_t low = 0, high = profile->count;
        while (low < high) {
            size_t middle = low + (high - low) / 2;
            const TrapSite *trap = &profile->sites[middle];
            if (trap->address == address) return trap;
            if (trap->address < address) low = middle + 1;
            else high = middle;
        }
    }
    return NULL;
}

static LONG WINAPI handle_trap(EXCEPTION_POINTERS *exception) {
    WindowsThread *thread = active;
    if (!thread || !thread->running ||
        exception->ExceptionRecord->ExceptionCode != EXCEPTION_ILLEGAL_INSTRUCTION)
        return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT *regs = exception->ContextRecord;
    uintptr_t pc = (uintptr_t)exception->ExceptionRecord->ExceptionAddress;
    if (regs->Rip != pc) return EXCEPTION_CONTINUE_SEARCH;
    kernel_rwlock_read_lock(&worker.process.locks.mm);
    const TrapSite *trap = find_trap(pc);
    if (!trap) {
        kernel_rwlock_read_unlock(&worker.process.locks.mm);
        return EXCEPTION_CONTINUE_SEARCH;
    }
    thread->running = 0;
    if (trap->kind != TRAP_SYSCALL) {
        regs->Rip = pc + trap->length;
        regs->EFlags &= ~0x10000u;
        emulate_fs(regs, trap);
        kernel_rwlock_read_unlock(&worker.process.locks.mm);
        thread->running = 1;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    kernel_rwlock_read_unlock(&worker.process.locks.mm);
    thread->saved = *regs;
    thread->saved.ContextFlags = CONTEXT_FULL;
    thread->saved.Rip = pc + trap->length;
    thread->saved.EFlags &= ~0x10000u; // RF is supplied by the exception machinery.
    thread->saved.Rcx = pc + 2;
    thread->saved.R11 = thread->saved.EFlags;
    regs->Rip = (uintptr_t)dispatch;
    regs->Rsp = thread->dispatch_sp;
    regs->EFlags &= ~0x10500u; // Clear RF, TF and DF before entering Win64 C code.
    return EXCEPTION_CONTINUE_EXECUTION;
}
#endif

// The process and its first thread, as a guest program starts (start_guest) or a fork child
// (windows_run_fork) does: worker.process is filled in, and its locks start here, in fine mode
// (core/kernel_lock.h). The thread's registers are its caller's to set; the dispatch stack is on
// the caller's frame, which never returns.
static int open_process(unsigned char *dispatch_end) {
    kernel_locks_init(&worker.process.locks, KERNEL_LOCKS_FINE);
    if (windows_signals_init(&worker.process, &kernel_block_hooks)) return reject("cannot set up signals");
    active = &main_thread;
    windows_threads_start(&active->guest, &worker.process);
    kernel_task_link(&active->guest.task);
    set_dispatch_stack(active, dispatch_end);
    return 0;
}

// Starts the engine: 0, or the worker's failure.
static int start_engine(void) {
#ifdef ELF_RUNTIME_X86_SHADOW
    const X86ShadowHost shadow_host = {
        .memory = &worker.image.memory,
        .allocate_code = shadow_allocate_code,
        .commit_code = shadow_commit_code,
        .writable_code = shadow_writable_code,
        .protect_page = shadow_protect_page,
        .lock_memory = shadow_lock_memory,
        .unlock_memory = shadow_unlock_memory,
        .fault = shadow_fault,
        .safe_point = shadow_safe_point,
        .policy = worker.policy,
        .insn = {.random = windows_get_random},
        .mode = worker.mode,
        .cache = windows_content_cache(worker.cache),
        .trace = worker.trace,
    };
    if (x86_shadow_init(&shadow_host))
        return reject("cannot initialize x86-64 shadow engine");
    if (!AddVectoredExceptionHandler(1, shadow_exception))
        return reject("cannot register the guest exception handler");
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &active->host,
                         THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT, FALSE, 0))
        return reject("cannot open the guest's first thread");
    windows_threads_set_kick(kick_thread);
#else
    if (!AddVectoredExceptionHandler(1, handle_trap)) return reject("cannot register guest exception handler");
    RtlCaptureContext(&worker.initial);
#endif
    return 0;
}

// Runs the guest on the first thread, from the registers it was given. Returns only if it cannot.
static int enter_guest(void) {
    active->running = 1;
#ifdef ELF_RUNTIME_X86_SHADOW
    uintptr_t shadow_pc = x86_shadow_lookup_or_translate(active->shadow.saved_rip);
    InterlockedExchange(&active->in_host, 0); // the entry passes the safe-point check
    x86_64_shadow_enter_asm(&active->shadow, shadow_pc);
#else
    RtlRestoreContext(&active->saved, NULL);
#endif
    return reject("guest context did not take control");
}

// ---- Snapshots (core/snapshot.h, refactor/11-snapshot.md) ----------------------------------------
//
// Taking one: the control channel (windows/control.h, `elfrun run --control NAME`) asks for it;
// core freezes every guest thread where it reaches the kernel (kernel_snapshot_take: the threads
// park in handle_syscall and shadow_safe_point) and writes the snapshot, which goes back to the
// client through the pipe; then the threads go on, or the process ends. Restoring one: `elfrun
// run --restore FILE` continues a process this worker or the Linux worker froze, with its pid and
// tids, and with this worker's standard streams, mounts (`--mount /=HOST_DIR` for a root that was a
// host directory, `--remap`) and CPU in place of the ones it was taken with. Both need the shadow
// engine, which steers a thread running guest code to a safe point and starts one at any
// instruction.

#ifdef ELF_RUNTIME_X86_SHADOW
static WindowsThread *thread_of(KernelTask *task) {
    WindowsGuestThread *guest = (WindowsGuestThread *)((char *)task - offsetof(WindowsGuestThread, task));
    return (WindowsThread *)((char *)guest - offsetof(WindowsThread, guest));
}

static void thread_state(void *host, KernelTask *task, uint64_t *tls, uint64_t *clear_child_tid) {
    (void)host;
    WindowsThread *thread = thread_of(task);
    *tls = thread->fs_base;
    *clear_child_tid = thread->guest.clear_tid;
}

static int untouched_pages(void *host, uint64_t start, uint64_t size, unsigned char *map) {
    (void)host;
    return windows_memory_untouched(start, size, map);
}

// The control thread's task: not one of the process's threads, but it holds the process's locks
// as one would while it stops them and writes the snapshot.
static KernelTask control_task = {.process = &worker.process};

// WindowsControlHost.take
static int take_snapshot(int (*emit)(void *context, const void *data, size_t size), void *context, char *message,
                         size_t capacity) {
    kernel_current = &control_task; // what the waits it makes let go of
    MmSpace space = windows_memory_space(&worker.image.memory, &worker.image.allocations);
    KernelSnapshotSave save = {
        .process = &worker.process, .files = &worker.kernel_files, .memory = &space,
        .brk_start = worker.image.brk_start, .brk = worker.image.brk, .cpu = &worker.cpu,
        .isa = &worker.policy.isa, .proc = &worker.mounts.vfs.proc, .untouched = untouched_pages,
        .thread_state = thread_state};
    SnapshotWriter writer;
    snapshot_writer_init(&writer, emit, context);
    int error = kernel_snapshot_take(&control_task, &save, &writer);
    snapshot_writer_release(&writer);
    if (error) snprintf(message, capacity, "%s", save.message);
    return error;
}

// WindowsControlHost.resume
static void resume_after_snapshot(int end) {
    if (end) {
        kernel_process_exit(&worker.process, 0);
        ExitProcess(0);
    }
    kernel_snapshot_resume(&control_task);
}

static const WindowsControlHost control_host = {.take = take_snapshot, .resume = resume_after_snapshot};
#endif

// Answers the control channel the launcher handed over (`--control`), once the process runs.
static int start_control(HANDLE pipe) {
    if (pipe == INVALID_HANDLE_VALUE) return 0;
#ifdef ELF_RUNTIME_X86_SHADOW
    if (windows_control_start(pipe, &control_host)) return reject("cannot start the control channel");
    return 0;
#else
    CloseHandle(pipe);
    return reject("a control channel needs the shadow engine (elfrun-shadow)");
#endif
}

#ifdef ELF_RUNTIME_X86_SHADOW
// The threads of the process being restored, main_thread first, each with the registers its
// snapshot recorded until the engine runs and it can take them (restore_guest).
static struct {
    WindowsThread **threads;
    unsigned char **records;
    size_t *sizes;
    size_t count;
} restoring;

// KernelSnapshotRestore.thread: a thread of the registry with the snapshot's tid, not running.
static int restore_thread(KernelSnapshotRestore *restore, const KernelSnapshotThreadRecord *record, KernelTask **task) {
    (void)restore;
    if (record->tls >= MM_ARENA_END) return -LINUX_EINVAL;
    size_t count = restoring.count;
    WindowsThread **threads = realloc(restoring.threads, (count + 1) * sizeof(*threads));
    if (threads) restoring.threads = threads;
    unsigned char **records = threads ? realloc(restoring.records, (count + 1) * sizeof(*records)) : NULL;
    if (records) restoring.records = records;
    size_t *sizes = records ? realloc(restoring.sizes, (count + 1) * sizeof(*sizes)) : NULL;
    if (sizes) restoring.sizes = sizes;
    WindowsThread *thread = !sizes ? NULL : count ? calloc(1, sizeof(*thread)) : &main_thread;
    unsigned char *regs = thread ? malloc(record->regs_size ? record->regs_size : 1) : NULL;
    if (count && thread && !regs) free(thread);
    if (!regs) return -LINUX_ENOMEM;
    if (count && !(thread->ready = CreateEventW(NULL, FALSE, FALSE, NULL))) {
        free(regs);
        free(thread);
        return -LINUX_ENOMEM;
    }
    memcpy(regs, record->regs, record->regs_size);
    if (!count) {
        windows_threads_start(&thread->guest, &worker.process);
        thread->guest.tid = record->tid; // the process's first thread may have ended before
    } else {
        windows_thread_add(&thread->guest, &main_thread.guest, record->tid);
        thread->in_host = 1; // until it enters guest code (enter_child)
    }
    thread->fs_base = record->tls;
    thread->guest.clear_tid = record->clear_child_tid;
    restoring.threads[count] = thread;
    restoring.records[count] = regs;
    restoring.sizes[count] = record->regs_size;
    restoring.count = count + 1;
    *task = &thread->guest.task;
    return 0;
}

// Reads the snapshot `file` into the empty process. NULL, or what failed.
static const char *read_snapshot(HANDLE file, const char *remap, char *message, size_t capacity) {
    LARGE_INTEGER size;
    HANDLE section = GetFileSizeEx(file, &size) && size.QuadPart
                         ? CreateFileMappingW(file, NULL, PAGE_READONLY, 0, 0, NULL) : NULL;
    const void *data = section ? MapViewOfFile(section, FILE_MAP_READ, 0, 0, 0) : NULL;
    if (section) CloseHandle(section);
    CloseHandle(file);
    if (!data) return "cannot read the snapshot";
    GuestCpuModel host;
    if (guest_cpu_host(GUEST_X86_64, &host)) return "cannot read the host CPU's features";
    MmSpace space = windows_memory_space(&worker.image.memory, &worker.image.allocations);
    KernelSnapshotRestore restore = {
        .process = &worker.process, .files = &worker.kernel_files, .memory = &space, .proc = &worker.mounts.vfs.proc,
        .epolls = windows_events_registry(), .block = &kernel_block_hooks, .host_cpu = &host,
        .translator = &x86_isa_translator, .host_kinds = windows_file_snapshot_kinds,
        .host_kind_count = sizeof(windows_file_snapshot_kinds) / sizeof(windows_file_snapshot_kinds[0]),
        .remap = remap, .thread = restore_thread};
    int error = kernel_snapshot_restore(&restore, data, (size_t)size.QuadPart);
    if (!error && !restoring.count)
        error = kernel_snapshot_fail(restore.message, sizeof(restore.message), -LINUX_EINVAL, "the snapshot has no thread");
    if (!error) {
        worker.cpu = restore.cpu;
        x86_insn_policy_set_cpu(&worker.policy, &worker.cpu, &restore.isa);
    }
    kernel_snapshot_restore_release(&restore);
    UnmapViewOfFile(data);
    if (error) {
        snprintf(message, capacity, "cannot restore the snapshot: %s", restore.message);
        return message;
    }
    worker.image.brk_start = restore.brk_start;
    worker.image.brk = restore.brk;
    // The stack outlives the program, which an execve replaces (windows_image_exec_build).
    const GuestRegion *stack = &worker.image.memory.stack;
    windows_allocations_keep(&worker.image.allocations, stack->start.value, stack->size);
    // The program, as a fork child takes it: its path, its open file and its arguments, which the
    // restore gave /proc/self.
    const KernelProcFs *proc = &worker.mounts.vfs.proc;
    KernelExec *exec = &worker.program.exec;
    snprintf(exec->path, sizeof(exec->path), "%s", proc->exe_path);
    snprintf(exec->program, sizeof(exec->program), "%s", proc->exe_path);
    if (proc->exe_file) exec->file = guest_file_retain(proc->exe_file);
    size_t argc = 0, length;
    for (size_t at = 0; at < proc->cmdline_len; at += length + 1, ++argc)
        length = strnlen(proc->cmdline + at, proc->cmdline_len - at);
    if (!(exec->argv = calloc(argc + 1, sizeof(*exec->argv)))) return "cannot allocate the arguments";
    for (size_t at = 0; exec->argc < argc; at += length + 1) {
        length = strnlen(proc->cmdline + at, proc->cmdline_len - at);
        char *argument = malloc(length + 1);
        if (!argument) return "cannot allocate the arguments";
        memcpy(argument, proc->cmdline + at, length);
        argument[length] = 0;
        exec->argv[exec->argc++] = argument;
    }
    return NULL;
}

// Continues the process the snapshot `options->snapshot` holds. Returns only if it cannot.
static int restore_guest(const WindowsWorkerOptions *options) {
    _Alignas(16) unsigned char dispatch_stack[DISPATCH_STACK_BYTES];
    worker.process = (KernelProcess){.machine = GUEST_X86_64, .abi = &guest_abi_x86_64, .memory = &worker.image.memory};
    // The process table comes from the snapshot: the process keeps its pid, its threads their tids.
    if (open_instance(options->instance, options->broker)) return reject("cannot set up the process's instance");
    kernel_locks_init(&worker.process.locks, KERNEL_LOCKS_FINE);
    if (windows_signals_init(&worker.process, &kernel_block_hooks)) return reject("cannot set up signals");
    char message[320];
    const char *failure = read_snapshot(options->snapshot, options->remap, message, sizeof(message));
    if (failure) return reject(failure);
    active = &main_thread;
    int error = start_engine();
    if (error) return error;
    // Each thread takes its registers, now that the engine knows the CPU's vector state.
    for (size_t index = 0; index < restoring.count; ++index) {
        WindowsThread *thread = restoring.threads[index];
        if (x86_shadow_thread_restore(&thread->shadow, NULL, restoring.records[index], restoring.sizes[index],
                                      thread->fs_base))
            return reject("cannot restore the snapshot: a thread's registers do not fit this CPU");
        free(restoring.records[index]);
    }
    set_dispatch_stack(&main_thread, dispatch_stack + sizeof(dispatch_stack));
    KernelProcessTable *table = &worker.instance.processes;
    int32_t host = (int32_t)GetCurrentProcessId();
    kernel_ptable_set_host(table, worker.process.pid, host, worker.process.pid);
    kernel_task_link(&main_thread.guest.task);
    if (main_thread.guest.tid != (uint32_t)worker.process.pid)
        kernel_ptable_set_host(table, (int32_t)main_thread.guest.tid, host, main_thread.guest.tid);
    for (size_t index = 1; index < restoring.count; ++index) {
        WindowsThread *thread = restoring.threads[index];
        HANDLE ready = thread->ready;
        uintptr_t native = _beginthreadex(NULL, 0, enter_child, thread, 0, NULL);
        if (!native) return reject("cannot start a thread of the snapshot");
        __atomic_store_n(&thread->host, (HANDLE)native, __ATOMIC_RELEASE); // closed as the thread exits
        kernel_task_link(&thread->guest.task);
        kernel_ptable_set_host(table, (int32_t)thread->guest.tid, host, thread->guest.tid);
        if (!SetEvent(ready)) return reject("cannot start a thread of the snapshot");
    }
    free(restoring.threads);
    free(restoring.records);
    free(restoring.sizes);
    restoring.threads = NULL;
    restoring.records = NULL;
    restoring.sizes = NULL;
    if ((error = start_control(options->control))) return error;
    return enter_guest();
}
#endif

// Runs worker.program, prepared, as the first program of the first process of the instance
// `options` name. Returns only if it cannot.
static int start_guest(const WindowsWorkerOptions *options) {
    _Alignas(16) unsigned char dispatch_stack[DISPATCH_STACK_BYTES];
#ifdef ELF_RUNTIME_X86_SHADOW
    // The guest's stack is memory of its own, which a fork child can have at the same address:
    // the Windows thread's stack is where the child's own thread stack is.
    // It is the first guest memory, which the layout (core/mm.h) puts at the top of the arena.
    unsigned char *guest_stack = windows_guest_alloc(&worker.image.memory, 0, GUEST_STACK_BYTES,
                                                     MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!guest_stack) return reject("cannot allocate the guest stack");
#else
    // In the Windows thread's reserved stack: exception dispatch uses guest RSP before the
    // handler can switch to an ordinary Win64 frame. A fork child cannot have it there.
    _Alignas(16) unsigned char guest_stack[GUEST_STACK_BYTES];
#endif
    GuestMemory *memory = &worker.image.memory;
    memory->stack = (GuestRegion){{(uintptr_t)guest_stack}, GUEST_STACK_BYTES, GUEST_READ | GUEST_WRITE};
    GuestAddress entry, sp;
    int error = windows_image_build(&loader, &worker.program, &worker.image, guest_stack, &entry, &sp);
    if (error == -LINUX_E2BIG) return reject("guest arguments exceed stack capacity");
    if (error) return reject("cannot load the program into the x86-64 guest");
    worker.process = (KernelProcess){.machine = GUEST_X86_64, .abi = &guest_abi_x86_64, .memory = &worker.image.memory};
    if (kernel_signal_set_cpu(&worker.process, &worker.cpu)) return reject("the guest's CPU has no signal frame layout");
    if (join_instance(options->instance, options->broker, 0)) return reject("cannot set up the process's instance");
    if ((error = open_process(dispatch_stack + sizeof(dispatch_stack)))) return error;
    if ((error = start_engine())) return error;
    if ((error = start_control(options->control))) return error;
#ifdef ELF_RUNTIME_X86_SHADOW
    translate_program();
    set_entry_state(&active->shadow, entry, sp);
#else
    set_entry_context(&active->saved, entry, sp);
#endif
    return enter_guest();
}

int windows_run_fork(HANDLE section) {
    _Alignas(16) unsigned char dispatch_stack[DISPATCH_STACK_BYTES];
    WindowsSnapshotView view;
    if (windows_snapshot_open(section, &view)) return reject("invalid fork snapshot");
    kernel_futex_init(&worker.futex);
    const ForkThread *thread;
    const char *failure = windows_image_set_page_size(&worker.image, &guest_abi_x86_64);
    if (!failure) failure = restore_fork(&view, &thread);
    if (failure) return reject(failure);
    int error = open_process(dispatch_stack + sizeof(dispatch_stack));
    if (error) return error;
    KernelTask *task = &active->guest.task;
    task->signal_mask = thread->signal_mask;
    task->altstack = thread->altstack;
    active->guest.clear_tid = thread->clear_tid;
    // CLONE_CHILD_SETTID, in the child's own memory.
    if (thread->set_tid && mapped(thread->set_tid, sizeof(uint32_t), GUEST_WRITE))
        __atomic_store_n((uint32_t *)(uintptr_t)thread->set_tid, (uint32_t)worker.process.pid, __ATOMIC_RELEASE);
    active->fs_base = thread->fs_base;
    if ((error = start_engine())) return error;
#ifdef ELF_RUNTIME_X86_SHADOW
    adopt_images(&view);
#endif
    GuestContext regs = thread->regs;
    regs.xsave = (unsigned char *)thread->xsave;
#ifdef ELF_RUNTIME_X86_SHADOW
    set_entry_state(&active->shadow, (GuestAddress){regs.rip}, (GuestAddress){regs.rsp});
    x86_shadow_load_context(&active->shadow, &regs);
    memcpy(x86_xsave_area(&active->shadow), thread->xsave, X86_XSAVE_BYTES);
    active->shadow.fs_base = thread->fs_base;
#else
    set_entry_context(&active->saved, (GuestAddress){regs.rip}, (GuestAddress){regs.rsp});
    load_context(&active->saved, &regs);
#endif
    windows_snapshot_close(&view);
    return enter_guest();
}

int windows_run_worker(const WindowsWorkerOptions *options) {
    int restoring = options->snapshot != INVALID_HANDLE_VALUE;
#ifndef ELF_RUNTIME_X86_SHADOW
    if (restoring) return reject("restoring a snapshot needs the shadow engine (elfrun-shadow)");
#endif
    if (!restoring && !options->argc) return reject("worker requires a guest program");
    if (options->instance == INVALID_HANDLE_VALUE || !options->broker) return reject("worker requires its instance");
#ifdef ELF_RUNTIME_ENGINE_TEST
    SetErrorMode(SEM_NOGPFAULTERRORBOX | SEM_FAILCRITICALERRORS);
#endif
    worker.trace = options->trace && !strcmp(options->trace, "1");
    linux_trace_set_mask(linux_trace_parse_env(options->trace));
    worker.stats = options->stats;
    // The instance's identity, which its process table keeps for the processes it starts.
    if (kernel_identity_setup(options->user, options->allow_setuid ? "1" : NULL))
        return reject("--user takes UID or UID:GID");
    const char *setting_error = configure_egress(options->egress, options->dns);
    if (!setting_error) setting_error = configure_engine(options);
    if (setting_error) return reject(setting_error);
#ifdef ELF_RUNTIME_X86_SHADOW
    worker.cache = options->cache;
#endif
    kernel_futex_init(&worker.futex);
    const char *page_error = windows_image_set_page_size(&worker.image, &guest_abi_x86_64);
    if (page_error) return reject(page_error);

    const char *failure = windows_mounts_from_options(&worker.mounts, options);
    open_descriptor_table();
    if (!failure) failure = mount_file_systems();
    if (failure) return reject(failure);
#ifdef ELF_RUNTIME_X86_SHADOW
    // The snapshot has the descriptors, the standard streams among them.
    if (restoring) return restore_guest(options);
#endif
    if (windows_files_install_standard(&worker.files, &kernel_block_hooks))
        return reject("cannot duplicate worker standard streams");

    int error = windows_image_open_program(&loader, options, &worker.kernel_files, &worker.mounts.vfs,
                                           &worker.program);
    if (error) {
        char message[64];
        snprintf(message, sizeof(message), "cannot run the guest program (Linux errno %d)", -error);
        return reject(message);
    }
    return start_guest(options);
}

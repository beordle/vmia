#include "worker/darwin_cross_engine.h"

#include "abi/cpu_model.h"
#include "abi/guest_abi.h"
#include "arch/ir/ir_jit_share.h"
#include "core/event/kernel_lock.h"
#include "core/linux_errno.h"
#include "core/task/exec_hooks.h"
#include "core/task/guest_thread.h"
#include "core/task/image.h"
#include "core/task/program_place.h"
#include "core/task/ptrace.h"
#include "core/task/seccomp.h"
#include "core/task/sys_process.h"
#include "core/task/sys_signal.h"
#include "core/task/task.h"
#include "core/task/vfork.h"
#include "core/util/debug_options.h"
#include "host/darwin/guest_futex.h"
#include "host/darwin/host_abilities.h"
#include "host/darwin/process.h"
#include "personality/darwin/program.h"
#include "worker/cross_elf.h"

#include <errno.h>
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#if defined(__aarch64__)
#include "arch/ir/emit_aarch64.h"
#define HOST_EMIT ir_a64_emit_jit
#define HOST_EMIT_RELOC ir_a64_emit_jit_reloc
#define HOST_CODE_MOVES 0
#else
#include "arch/ir/emit_x86_64.h"
#define HOST_EMIT ir_x64_emit_jit
#define HOST_EMIT_RELOC ir_x64_emit_jit_reloc
#define HOST_CODE_MOVES 1 // IrJitShare.movable
#endif

enum {
    SHARED_META_BYTES = 32 << 20,
    SHARED_CODE_BYTES = 32 << 20,
    THREAD_CODE_BYTES = 2 << 20,       // with the shared code beside it
    THREAD_CODE_ALONE_BYTES = 4 << 20, // without
    NO_CODE_BYTES = 1 << 16,           // ir_jit's smallest: nothing is written there
};

struct Thread;

// A guest process of this engine: one it made (`own_space`), or one that came from another
// (`native`, whose object `self.host` is).
typedef struct Process {
    KernelInprocessChild self; // for kernel_inprocess_end
    DarwinGuestSpace *space, own_space;
    KernelFutexWords futex_words;
    struct Thread *first; // of a process made here: the storage of its first thread
    CrossSpace shared; // what its threads share
    _Atomic size_t threads;
    int native;
    struct Process *next;
} Process;

typedef struct Thread {
    DarwinGuestThread own;    // of a thread made here
    DarwinGuestThread *guest; // `own`, or another engine's
    Process *process;
    CrossThread *core;
    void *code;
    size_t code_size;
    uint64_t clear_tid;
    // A new process's first thread starts this program (inprocess_load).
    int at_program;
    GuestAddress sp, entry;
    int exit_code;
    int joinable;
    _Atomic int started, interrupted;
    sigjmp_buf exit;
    struct Thread *next_buried;
} Thread;

typedef struct {
    KernelVforkChild child;
    uint64_t tls, clear_tid;
} InlineVfork;

static struct {
    pthread_mutex_t lock; // the lists
    Process *processes;
    Thread *buried;
    pthread_once_t once;
    int generates_code;
    int cpu_chosen;
    GuestCpuModel cpu;
    IrJitShare share;
    int shared;
    KernelInprocess *inprocess;           // NULL while the host process runs one guest process
    KernelInprocess own_inprocess;        // where no worker gave one
    const KernelInprocessOps *native_ops; // the other engine's, or NULL
} engine = {.lock = PTHREAD_MUTEX_INITIALIZER, .once = PTHREAD_ONCE_INIT};

static const KernelInprocessOps inprocess_ops;

static Thread *thread_of(KernelTask *task) { return ((DarwinGuestThread *)(void *)task)->engine_state; }

// This engine's process that `process`, or the parent a vfork child runs in, is; NULL: another's.
static Process *process_of(const KernelProcess *process) {
    for (KernelProcess *parent; process && (parent = kernel_vfork_parent(process)); process = parent) {}
    pthread_mutex_lock(&engine.lock);
    Process *found = engine.processes;
    while (found && found->self.process != process) found = found->next;
    pthread_mutex_unlock(&engine.lock);
    return found;
}

static void list_process(Process *process) {
    pthread_mutex_lock(&engine.lock);
    process->next = engine.processes;
    engine.processes = process;
    pthread_mutex_unlock(&engine.lock);
}

static void unlist_process(Process *process) {
    pthread_mutex_lock(&engine.lock);
    for (Process **link = &engine.processes; *link; link = &(*link)->next)
        if (*link == process) {
            *link = process->next;
            break;
        }
    pthread_mutex_unlock(&engine.lock);
}

// ---- Code ---------------------------------------------------------------------------------------------

static void code_begins(void *code, size_t size, void *context) {
    (void)code, (void)size, (void)context;
    darwin_jit_write_protect(0);
}

static void code_written(void *code, size_t used, void *context) {
    (void)context;
    darwin_jit_write_protect(1);
    if (used) sys_icache_invalidate(code, used);
}

static const IrJitExecOps exec_ops = {.begin_write = code_begins, .end_write = code_written};
static const IrJitShareExecOps share_exec_ops = {.begin_write = code_begins, .end_write = code_written};

static void *map_code(size_t size) {
    int code = engine.generates_code;
    void *at = mmap(NULL, size, PROT_READ | PROT_WRITE | (code ? PROT_EXEC : 0),
                    MAP_PRIVATE | MAP_ANON | (code ? MAP_JIT : 0), -1, 0);
    return at == MAP_FAILED ? NULL : at;
}

static void start_engine(void) {
    engine.generates_code = darwin_host_abilities()->generate_code;
    if (!engine.cpu_chosen) {
        // The CPU the instance's other programs see, as far as it is a named one.
        const GuestCpuModel *shown = darwin_guest_cpu();
        if (shown && shown->machine == GUEST_AARCH64 && shown->baseline != GUEST_CPU_HOST) engine.cpu = *shown;
        else (void)cross_cpu_model(NULL, &engine.cpu, NULL, 0); // the default is always there
        engine.cpu_chosen = 1;
    }
    const char *share = debug_option("shadow-share");
    if (!engine.generates_code || (share && !strcmp(share, "off"))) return;
    void *meta = mmap(NULL, SHARED_META_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    void *code = map_code(SHARED_CODE_BYTES);
    if (meta != MAP_FAILED && code &&
        !ir_jit_share_init(&engine.share, meta, SHARED_META_BYTES, code, SHARED_CODE_BYTES, &share_exec_ops)) {
        ir_jit_share_set_reloc_emitter(&engine.share, HOST_EMIT_RELOC, HOST_CODE_MOVES);
        engine.shared = 1;
        return;
    }
    if (meta != MAP_FAILED) munmap(meta, SHARED_META_BYTES);
    if (code) munmap(code, SHARED_CODE_BYTES);
}

// Where the host generates no code: the IR's interpreter takes every block.
static int emit_nothing(const IrBlock *block, uint8_t *out, size_t cap, size_t *used) {
    (void)block, (void)out, (void)cap, (void)used;
    return -1;
}

static IrJitEmitFn emitter(void) { return engine.generates_code ? HOST_EMIT : emit_nothing; }

// ---- Threads' storage ---------------------------------------------------------------------------------

static void free_thread(Thread *thread) {
    if (!thread) return;
    cross_thread_free(thread->core);
    if (thread->code) munmap(thread->code, thread->code_size);
    free(thread);
}

static void reap_buried(void) {
    pthread_mutex_lock(&engine.lock);
    Thread *buried = engine.buried;
    engine.buried = NULL;
    pthread_mutex_unlock(&engine.lock);
    while (buried) {
        Thread *thread = buried;
        buried = thread->next_buried;
        if (!pthread_join(thread->own.host, NULL)) free_thread(thread);
    }
}

// The storage of a thread made here goes once its host thread is gone.
static void bury(Thread *thread) {
    pthread_mutex_lock(&engine.lock);
    thread->next_buried = engine.buried;
    engine.buried = thread;
    pthread_mutex_unlock(&engine.lock);
}

// A thread of `process`, `guest`'s (NULL: its own), without its CPU.
static Thread *new_thread(Process *process, DarwinGuestThread *guest) {
    reap_buried();
    Thread *thread = calloc(1, sizeof(*thread));
    if (!thread) return NULL;
    thread->process = process;
    thread->guest = guest ? guest : &thread->own;
    thread->guest->engine_state = thread;
    thread->own.task.process = process->self.process;
    thread->code_size = !engine.generates_code ? NO_CODE_BYTES
                        : engine.shared        ? THREAD_CODE_BYTES
                                               : THREAD_CODE_ALONE_BYTES;
    if ((thread->code = map_code(thread->code_size))) return thread;
    thread->guest->engine_state = NULL;
    free(thread);
    return NULL;
}

static int thread_has_cpu(Thread *thread) {
    if (!thread->core) return -LINUX_ENOMEM;
    if (engine.shared) cross_thread_attach_share(thread->core, &engine.share);
    return 0;
}

static int new_cpu(Thread *thread, const CrossGuest *guest) {
    thread->core = cross_thread_new(guest, &thread->process->shared, &engine.cpu, &exec_ops, emitter(), thread->code,
                                    thread->code_size);
    return thread_has_cpu(thread);
}

// The CPU of `from`, in its clone, which returns 0 on `stack` (0: its own) with `tls`.
static int clone_cpu(Thread *thread, const Thread *from, const GuestContext *regs, uint64_t stack, uint64_t tls) {
    thread->core = cross_thread_clone(from->core, regs, &thread->process->shared, &engine.cpu, &exec_ops, emitter(),
                                      thread->code, thread->code_size, stack, tls);
    return thread_has_cpu(thread);
}

// ---- The end of a thread, and of a process (core/task/guest_thread.h) ----------------------------------

__attribute__((noreturn)) static void thread_exit(KernelTask *task, int status) {
    Thread *thread = thread_of(task);
    thread->exit_code = status & 0xff;
    siglongjmp(thread->exit, 1);
}

__attribute__((noreturn)) static void process_exit(KernelTask *task, int status) {
    (void)task;
    darwin_guest_on_exit(status & 0xff);
    darwin_host_end(status & 0xff);
}

__attribute__((noreturn)) static void process_dies(KernelTask *task, int signal) {
    darwin_guest_on_exit(128 + (signal & 0x7f));
    task->process->host->proc->default_action(signal);
    darwin_host_end(128 + (signal & 0x7f));
}

static int64_t finish_vfork(Thread *thread, GuestContext *regs, int64_t host, int32_t status) {
    KernelTask *task = &thread->guest->task;
    KernelVforkChild *child = kernel_vfork_child(task->process);
    InlineVfork *save = (InlineVfork *)child;
    int64_t result = host;
    task->regs = regs;
    sigset_t all, previous;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &previous);
    if (!host) kernel_vfork_exit(task, status);
    kernel_vfork_join(task, &result);
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    cross_thread_set_tls(thread->core, save->tls);
    thread->clear_tid = save->clear_tid;
    if (kernel_vfork_release(child)) free(save);
    return kernel_ptable_pid_visible(kernel_process_table(task->process), task->process->pid, (int32_t)result);
}

static int64_t vfork_end(KernelTask *task, int32_t status) {
    return finish_vfork(thread_of(task), task->regs, 0, status);
}

static const KernelThreadHost thread_host = {.inprocess = &engine.inprocess,
                                             .thread_exit = thread_exit,
                                             .process_exit = process_exit,
                                             .process_dies = process_dies,
                                             .vfork_end = vfork_end};

static void clear_tid_word(Thread *thread) {
    KernelProcess *process = thread->process->self.process;
    GuestMemory *memory = &thread->process->space->memory;
    const uint64_t address = thread->clear_tid;
    if (!address || (address & 3)) return;
    kernel_rwlock_read_lock(&process->locks.mm);
    if (guest_memory_piece_prefix(memory, (GuestAddress){address}, 4, GUEST_WRITE) == 4) {
        atomic_store_explicit((_Atomic uint32_t *)guest_memory_data(memory, address), 0, memory_order_release);
        kernel_futex_wake_word(darwin_guest_futex_table(process), memory, address, 1);
    }
    kernel_rwlock_read_unlock(&process->locks.mm);
}

// The calling guest thread ended (thread_exit): its tid word, its record, and with the last thread the
// process, alone or with the host process. The thread's storage is its caller's again.
static void finish_thread(Thread *thread) {
    Process *process = thread->process;
    KernelTask *task = &thread->guest->task;
    clear_tid_word(thread);
    kernel_lock_acquire(task, KSYS_LOCK_ALL);
    kernel_task_exit(task);
    darwin_guest_thread_detach(thread->guest);
    const size_t left = atomic_fetch_sub_explicit(&process->threads, 1, memory_order_acq_rel) - 1;
    kernel_lock_release(task);
    if (!left) {
        const int32_t ending = kernel_process_ending(process->self.process);
        const int signal = ending & 0x7f;
        const int status = ending < 0 ? thread->exit_code : signal ? 128 + signal : (ending >> 8) & 0xff;
        if (!kernel_inprocess_ends_alone(engine.inprocess, process->self.process)) {
            darwin_guest_on_exit(status);
            darwin_host_end(status);
        }
        KernelInprocessChild self = process->self;
        kernel_inprocess_end(engine.inprocess, &self, status); // lets go of `process` (process_release)
    }
    kernel_current = NULL;
}

// ---- Running ------------------------------------------------------------------------------------------

static void interrupt(void *context) {
    (void)context;
    DarwinGuestThread *guest = darwin_guest_thread_current();
    Thread *thread = guest ? guest->engine_state : NULL;
    if (thread) atomic_store_explicit(&thread->interrupted, 1, memory_order_release);
}

static const DarwinSignalEngine signal_engine = {.interrupt = interrupt};

static int run_interrupted(void *context) {
    return atomic_exchange_explicit(&((Thread *)context)->interrupted, 0, memory_order_acq_rel);
}

static void run_safe_point(void *context, GuestContext *regs, const KernelGuestFault *fault) {
    kernel_thread_safe_point(&thread_host, &((Thread *)context)->guest->task, regs, fault);
}

static int is_execve(GuestMachine machine, uint64_t number) {
    return machine == GUEST_AARCH32 ? number == 11 || number == 387 : number == 221 || number == 281;
}

static void run_syscall(void *context, GuestSyscall *call) {
    Thread *thread = context;
    KernelTask *task = &thread->guest->task;
    const GuestMachine machine = task->process->abi->machine;
    task->regs = call->regs;
    GuestSyscallResult result = machine == GUEST_AARCH32 ? linux_aarch32_syscall(task, call) : linux_aarch64_syscall(task, call);
    // An inline vfork child's execve started its program in a process of its own: the thread is its
    // parent's again.
    if (is_execve(machine, call->number) && result.value > 0 && kernel_vfork_active(task->process)) {
        kernel_lock_widen(task, KSYS_LOCK_ALL);
        result.value = finish_vfork(thread, call->regs, result.value, 0);
    }
    kernel_thread_syscall_end(&thread_host, task, call, result);
}

__attribute__((noreturn)) static void run_failed(void *context) { thread_exit(&((Thread *)context)->guest->task, 125); }

static const CrossRunHost run_host = {
    .interrupted = run_interrupted, .safe_point = run_safe_point, .syscall = run_syscall, .failed = run_failed};

static void *thread_main(void *argument) {
    Thread *thread = argument;
    while (!atomic_load_explicit(&thread->started, memory_order_acquire)) sched_yield();
    const int ends_with_process = thread == thread->process->first; // its storage: process_release's
    if (sigsetjmp(thread->exit, 0)) {
        finish_thread(thread);
        if (!ends_with_process) bury(thread);
        return NULL;
    }
    KernelTask *task = &thread->own.task;
    darwin_guest_thread_enter(&thread->own);
    kernel_current = task;
    // Its creator ends its clone, and lists it, under the ALL class, which this waits for.
    kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
    kernel_lock_release(task);
    if (thread->at_program &&
        cross_thread_start(thread->core, cross_guest(task->process->abi->machine), thread->entry.value,
                           thread->sp.value, 0, NULL))
        thread_exit(task, 125);
    cross_thread_run(thread->core, task, &run_host, thread);
}

// The host thread of `thread`, and its record. 0, or a negative Linux errno.
static int start_host_thread(Thread *thread) {
    pthread_t host;
    int error = darwin_guest_create_host_thread(&host, thread_main, thread);
    if (error) return -darwin_linux_errno(error);
    thread->joinable = 1;
    darwin_guest_thread_attach(&thread->own, host);
    atomic_fetch_add_explicit(&thread->process->threads, 1, memory_order_acq_rel);
    atomic_store_explicit(&thread->started, 1, memory_order_release);
    return 0;
}

// ---- HostTask -----------------------------------------------------------------------------------------

static int64_t clone_thread(KernelTask *parent, const uint64_t args[6]) {
    Thread *from = thread_of(parent);
    const uint64_t flags = args[0];
    Thread *thread = new_thread(from->process, NULL);
    if (!thread) return -LINUX_ENOMEM;
    int error = clone_cpu(thread, from, parent->regs, args[1],
                          flags & KERNEL_CLONE_SETTLS ? args[4] : cross_thread_get_tls(from->core));
    if (error) {
        free_thread(thread);
        return error;
    }
    if (flags & KERNEL_CLONE_CHILD_CLEARTID) thread->clear_tid = args[3];
    kernel_task_clone(&thread->own.task, parent, 1);
    error = kernel_task_clone_files(&thread->own.task, parent, flags);
    thread->own.tid = (int32_t)args[5];
    if (!error) error = start_host_thread(thread);
    if (error) {
        kernel_task_release(&thread->own.task);
        free_thread(thread);
        return error;
    }
    return args[5];
}

static int64_t start_vfork(KernelTask *task, const uint64_t args[6]) {
    Thread *thread = thread_of(task);
    const uint64_t flags = args[0], stack = args[1];
    if (!task->regs) return -LINUX_ENOSYS;
    InlineVfork *save = calloc(1, sizeof(*save));
    if (!save) return -LINUX_ENOMEM;
    save->tls = cross_thread_get_tls(thread->core);
    save->clear_tid = thread->clear_tid;
    sigset_t all, previous;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &previous);
    int error = kernel_vfork_start(task, &save->child, flags, save);
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    if (error) {
        free(save);
        return error;
    }
    if (flags & KERNEL_CLONE_SETTLS) cross_thread_set_tls(thread->core, args[4]);
    thread->clear_tid = flags & KERNEL_CLONE_CHILD_CLEARTID ? args[3] : 0;
    if (stack) task->process->abi->set_stack_pointer(task->regs, stack);
    return 0;
}

static int64_t fork_task(KernelTask *task, const uint64_t args[6]) {
    return args[0] & KERNEL_CLONE_VM ? start_vfork(task, args) : darwin_guest_fork(task, args);
}

static int64_t set_tid_address(KernelTask *task, uint64_t address) {
    thread_of(task)->clear_tid = address;
    return 0;
}

static void thread_bases(KernelTask *task, int set, uint64_t bases[2]) {
    Thread *thread = thread_of(task);
    if (set) cross_thread_set_tls(thread->core, bases[0]);
    else bases[0] = cross_thread_get_tls(thread->core), bases[1] = 0;
}

static const HostTask cross_task = {
    .clone_thread = clone_thread, .fork = fork_task, .execve = darwin_guest_execve, .futex = darwin_guest_futex,
    .set_tid_address = set_tid_address, .thread_bases = thread_bases, .prlimit = darwin_guest_prlimit,
    .usage = darwin_guest_usage, .clone_fs_vfork = 1};

// ---- Programs -----------------------------------------------------------------------------------------

static const char *check_program(const KernelProgram *program) {
    if (kernel_darwin_program(program)) return "a Mach-O program, in a process that started a 32-bit ARM one";
    if (program->image.interpreter && (program->interpreter.fixed || program->interpreter.interpreter))
        return "dynamic ELF requires an ET_DYN interpreter without PT_INTERP";
    return NULL;
}

// `program` into `space`, which is empty. 0, or a negative Linux errno.
static int install_program(DarwinGuestSpace *space, KernelProcess *process, KernelProgram *program, GuestAddress *sp,
                           GuestAddress *entry) {
    const GuestMachine machine = program->image.machine;
    pthread_once(&engine.once, start_engine);
    darwin_space_set_machine(space, machine);
    MmSpace view = darwin_space_mm(space);
    GuestCpuAux cpu;
    guest_cpu_auxv(&engine.cpu, &cpu);
    unsigned char random[16];
    arc4random_buf(random, sizeof(random));
    KernelProgramPlaced placed;
    int error = kernel_program_place(&view, process->instance, program, &cpu, random, &placed);
    if (error) return error;
    darwin_guest_process_image(process, placed.base, (size_t)(placed.brk - placed.base), placed.brk);
    kernel_process_program_installed(process, cross_guest(machine)->abi, placed.vdso);
    *sp = placed.sp;
    *entry = placed.entry;
    return 0;
}

static void empty_space(DarwinGuestSpace *space, GuestMachine machine) {
    GuestMemory *memory = &space->memory;
    MmSpace view = kernel_image_space(darwin_space_mm(space), machine);
    if (memory->stack.size) {
        view.host->unmap(&view, memory->stack.start.value, memory->stack.size);
        memory->stack = (GuestRegion){0};
    }
    mm_reset(&view);
    kernel_objects_forget(memory);
    guest_regions_dispose(memory);
    darwin_space_reset(space);
}

// DarwinGuestEngine.replace: the call ends in the new program's registers.
static int replace_program(KernelProgram *program) {
    KernelTask *task = kernel_current;
    Thread *thread = thread_of(task);
    Process *process = thread->process;
    empty_space(process->space, process->self.process->abi->machine);
    GuestAddress sp, entry;
    int error = install_program(process->space, process->self.process, program, &sp, &entry);
    if (error) return error;
    cross_space_exec(&process->shared);
    thread->guest->tid = process->self.process->pid; // the calling thread leads the process from now on
    thread->clear_tid = 0;
    return cross_thread_start(thread->core, cross_guest(process->self.process->abi->machine), entry.value, sp.value, 0,
                              task->regs);
}

const DarwinGuestEngine darwin_cross_guest_engine = {
    .machine = GUEST_AARCH64, .compat32 = GUEST_AARCH32, .abi = &guest_abi_aarch64, .check = check_program,
    .replace = replace_program, .task = &cross_task};

// ---- Guest processes in this host process (core/task/inprocess.h) ---------------------------------------
//
// One table for the processes of both engines. A child is its creator's engine's; one of the other
// engine that loads an ARM program comes here as it runs (run_moved), and stays the other's to release.

// `process` runs in this engine from now on, over what `self` and `space` say. 0, or -1 without memory.
static int take_process(Process *process) {
    KernelProcess *kernel = process->self.process;
    if (cross_space_init(&process->shared, &process->space->memory)) return -1;
    exec_hooks_set(&process->space->memory, &cross_exec_hooks, &process->shared);
    kernel_futex_table_words(&process->futex_words, darwin_guest_futex_table(kernel), &kernel_block_hooks, 0);
    kernel->futex_words = &process->futex_words;
    (void)kernel_signal_set_cpu(kernel, &engine.cpu); // of a machine whose frames are known
    darwin_guest_process_set_engine(kernel, &darwin_cross_guest_engine, &signal_engine);
    list_process(process);
    return 0;
}

// The end of a process that take_process took, with its memory no longer run.
static void free_process(Process *process) {
    cross_space_destroy(&process->shared);
    free(process);
}

static void inprocess_release(void *context, KernelInprocessChild *child) {
    Process *process = process_of(child->process);
    if (!process) {
        engine.native_ops->process_release(context, child);
        return;
    }
    unlist_process(process);
    if (process->native) {
        engine.native_ops->process_release(context, child);
        free_process(process);
        return;
    }
    Thread *first = process->first;
    darwin_guest_process_free(process->self.process);
    darwin_space_destroy(process->space);
    free_process(process);
    if (first && first->joinable) bury(first);
    else free_thread(first);
}

static int inprocess_new(void *context, KernelTask *creator, KernelInprocessChild *out) {
    Process *parent = process_of(creator->process);
    if (!parent) return engine.native_ops->process_new(context, creator, out);
    Process *process = calloc(1, sizeof(*process));
    if (!process) return -LINUX_ENOMEM;
    process->space = &process->own_space;
    int error = darwin_space_init_like(process->space, parent->space);
    if (error) {
        free(process);
        return error;
    }
    KernelInprocessChild *self = &process->self;
    error = darwin_guest_process_new(creator->process, &process->space->memory, process->space, &self->process,
                                     &self->files, &self->kernel_files);
    if (error) {
        darwin_space_destroy(process->space);
        free(process);
        return error;
    }
    self->host = process;
    if (take_process(process)) {
        darwin_guest_process_free(self->process);
        darwin_space_destroy(process->space);
        free(process);
        return -LINUX_ENOMEM;
    }
    if (!(process->first = new_thread(process, NULL))) {
        inprocess_release(context, self);
        return -LINUX_ENOMEM;
    }
    self->task = &process->first->own.task;
    *out = *self;
    return 0;
}

static MmSpace inprocess_space(void *context, KernelProcess *process) {
    Process *own = process_of(process);
    return own ? darwin_space_mm(own->space) : engine.native_ops->space(context, process);
}

static void inprocess_space_forked(void *context, KernelInprocessChild *child, KernelProcess *parent) {
    Process *process = process_of(child->process), *from = process_of(parent);
    if (!process || !from) {
        engine.native_ops->space_forked(context, child, parent);
        return;
    }
    darwin_space_forked(process->space, from->space); // a file it cannot keep: its pages stay
    cross_space_fork(&process->shared, &from->shared);
    darwin_guest_process_forked(child->process, parent);
}

static int inprocess_fork(void *context, KernelTask *parent, KernelInprocessChild *child,
                          const KernelCloneArgs *request) {
    Process *process = process_of(child->process);
    if (!process) return engine.native_ops->thread_fork(context, parent, child, request);
    Thread *from = thread_of(parent), *first = process->first;
    first->clear_tid = request->flags & KERNEL_CLONE_CHILD_CLEARTID ? request->child_tid : 0;
    return clone_cpu(first, from, parent->regs, request->stack,
                     request->flags & KERNEL_CLONE_SETTLS ? request->tls : cross_thread_get_tls(from->core));
}

static int inprocess_load(void *context, KernelInprocessChild *child, void *opaque) {
    Process *process = process_of(child->process);
    if (!process) return engine.native_ops->load(context, child, opaque);
    KernelProgram *program = opaque;
    Thread *first = process->first;
    int error = install_program(process->space, child->process, program, &first->sp, &first->entry);
    if (!error) error = new_cpu(first, cross_guest(child->process->abi->machine));
    kernel_program_release(program);
    *program = (KernelProgram){0};
    first->at_program = 1;
    return error;
}

static int64_t inprocess_start(void *context, KernelInprocessChild *child, int at_program) {
    Process *process = process_of(child->process);
    if (!process) return engine.native_ops->thread_start(context, child, at_program);
    process->first->own.tid = child->task->tid;
    int error = start_host_thread(process->first);
    return error ? error : child->task->tid;
}

static const KernelInprocessOps inprocess_ops = {
    .process_new = inprocess_new, .space = inprocess_space, .space_forked = inprocess_space_forked,
    .thread_fork = inprocess_fork, .load = inprocess_load, .thread_start = inprocess_start,
    .process_release = inprocess_release};

// The host process runs one guest process, its root, which is this engine's: the ones it makes are in
// this host process too. No lock of the process is held.
static void start_inprocess(void) {
    kernel_inprocess_init(&engine.own_inprocess, darwin_guest_process(), &inprocess_ops, NULL, getpid());
    darwin_guest_set_inprocess(&engine.own_inprocess);
    engine.inprocess = &engine.own_inprocess;
}

// `guest`, the calling host thread's and the only one of the process `self`, runs a program here from
// its entry; `call`, or NULL, is the execve it comes from, with its locks held. Returns once the thread
// ended, or a status when it cannot start.
static int run_process(DarwinGuestThread *guest, const KernelInprocessChild *self, GuestAddress sp, GuestAddress entry,
                       const GuestSyscall *call, GuestSyscallResult result) {
    KernelTask *task = &guest->task;
    pthread_once(&engine.once, start_engine);
    Process *process = calloc(1, sizeof(*process));
    if (!process) return 125;
    process->self = *self;
    process->space = (DarwinGuestSpace *)(void *)((char *)self->process->memory - offsetof(DarwinGuestSpace, memory));
    process->native = 1;
    atomic_init(&process->threads, 1);
    if (take_process(process)) {
        free(process);
        return 125;
    }
    guest->tid = self->process->pid;
    Thread *thread = new_thread(process, guest);
    _Alignas(64) uint64_t words[CROSS_CONTEXT_WORDS] = {0};
    GuestContext *regs = (GuestContext *)(void *)words;
    const CrossGuest *program = cross_guest(self->process->abi->machine);
    if (!thread || new_cpu(thread, program) || cross_thread_start(thread->core, program, entry.value, sp.value, 0, regs))
        return 125;
    if (!sigsetjmp(thread->exit, 0)) {
        if (call) {
            GuestSyscall ending = *call;
            ending.regs = task->regs = regs;
            kernel_thread_syscall_end(&thread_host, task, &ending, result);
            cross_thread_load_regs(thread->core, regs, 0);
        }
        if (!engine.inprocess) start_inprocess();
        cross_thread_run(thread->core, task, &run_host, thread);
    }
    finish_thread(thread);
    free_thread(thread); // the guest's thread is its engine's
    return 0;
}

// ---- After the AArch64 shadow engine (fixed_native.h) ----------------------------------------------------

#if defined(__aarch64__)
static const char *successor_install(DarwinGuestSpace *space, KernelProcess *process, KernelProgram *program,
                                     GuestAddress *sp, GuestAddress *entry) {
    return install_program(space, process, program, sp, entry) ? "cannot load the 32-bit ARM program" : NULL;
}

static void successor_run(const FixedNativeMove *move) {
    int status = run_process(move->thread, &move->self, move->sp, move->entry, move->call, move->result);
    if (!status) return;
    fprintf(stderr, "vmia: no memory to run a 32-bit ARM program\n");
    darwin_host_end(status);
}

static const KernelInprocessOps *successor_ops(const KernelInprocessOps *native) {
    engine.native_ops = native;
    return &inprocess_ops;
}

static void successor_inprocess(KernelInprocess *inprocess) { engine.inprocess = inprocess; }

const FixedNativeSuccessor darwin_cross_successor = {.install = successor_install, .run = successor_run,
                                                     .inprocess_ops = successor_ops,
                                                     .set_inprocess = successor_inprocess};
#endif

// ---- Alone ----------------------------------------------------------------------------------------------

const char *darwin_cross_choose_cpu(const char *name) {
    static char message[96];
    const char *error = cross_cpu_model(name, &engine.cpu, message, sizeof(message));
    if (!error) engine.cpu_chosen = 1;
    return error;
}

const char *darwin_cross_first_program(DarwinGuestSpace *space, size_t argc, char *const argv[], size_t envc,
                                       char *const envp[], GuestAddress *sp, GuestAddress *entry) {
    KernelProgram program;
    if (darwin_guest_first_program(argc, argv, envc, envp, &program)) return "cannot run the program";
    const char *error = check_program(&program);
    if (!error) {
        darwin_guest_show_cpu(&engine.cpu);
        darwin_guest_show_program(&program);
        if (install_program(space, darwin_guest_process(), &program, sp, entry)) error = "cannot load the program";
    }
    kernel_program_release(&program);
    return error;
}

int darwin_cross_run(GuestAddress sp, GuestAddress entry) {
    DarwinGuestThread *guest = darwin_guest_thread_current();
    kernel_current = &guest->task;
    const KernelInprocessChild self = {.process = darwin_guest_process(), .task = &guest->task};
    int status = run_process(guest, &self, sp, entry, NULL, (GuestSyscallResult){0});
    if (status) return status;
    pthread_exit(NULL); // the root's other threads go on
}

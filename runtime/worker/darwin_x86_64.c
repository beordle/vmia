// The macOS x86-64 worker: one guest process of an instance (host/darwin/instance.c), whose x86-64
// code the shadow engine translates (engine/shadow/x86_64.c, hosted by shadow_x86_64.c) and Rosetta
// runs; the kernel layer is every macOS worker's, darwin_guest.c over core/. Mirror:
// worker/darwin_aarch64.c, host/darwin/fixed_native.c.
//
// The process lock is the one darwin_guest_init is given: a thread holds it from the start of a
// system call to its end (and lets go of it where the call sleeps), and while it takes its signals.
// The engine reads guest code under it too (lock_memory), unless its thread holds it already.
#include "../host/darwin/darwin_guest.h"
#include "../host/darwin/guest_futex.h"
#include "../host/darwin/memory_x86_64.h"
#include "../host/darwin/process.h"
#include "../host/darwin/program_x86_64.h"
#include "../host/darwin/shadow_x86_64.h"
#include "../host/darwin/switches.h"
#include "../host/darwin/worker_start.h"
#include "../abi/guest_abi.h"
#include "../arch/x86_64/insn_isa.h"
#include "../engine/shadow/gdb_rsp.h"
#include "core/util/debug_options.h"
#include "host/posix/errno_map.h"
#include "core/task/cred.h"
#include "core/task/signal.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_process.h"
#include "core/task/sys_signal.h"
#include "core/task/sys_task.h"
#include "core/task/seccomp.h"
#include "core/task/task.h"
#include "core/snapshot/snapshot.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    X86ThreadState state; // first: the engine's state is the thread's
    DarwinGuestThread thread;
    DarwinX86ThreadStacks stacks;
    uint64_t clear_tid;
    sigjmp_buf exit; // where the host thread ends, once its guest thread has
} X86Thread;

static struct {
    GuestMemory memory;
    DarwinX86Memory space;
    X86ShadowSpace *shadow;
    GuestCpuModel model;
    X86InsnPolicy policy;
    pthread_mutex_t lock; // the process lock
    unsigned threads;     // live guest threads
    int polling;          // the engine checks for safe points (more than one thread ever)
    int exec_pending;     // execve replaced the program: the thread starts it as the call ends
    GuestAddress exec_entry, exec_stack;
    GuestMemory exec_memory;    // the new program's, built (build_program) and not yet the process's
    DarwinX86Memory exec_space;
    GuestHost host;       // darwin_guest_host, with this engine's operations first
} worker;

static _Alignas(64) X86Thread main_thread;
// Whether the calling thread holds the process lock (a system call, a signal delivery), and the
// depth of lock_memory's own.
static _Thread_local int holding, memory_depth;
// A fork child, until its system call ends.
static _Thread_local int forked_child;

static int report(const char *what) {
    fprintf(stderr, "vmia: %s\n", what);
    return 125;
}

static X86Thread *of_state(X86ThreadState *state) { return (X86Thread *)(void *)state; }

static X86Thread *running(void) {
    DarwinGuestThread *thread = darwin_guest_thread_current();
    return thread ? (X86Thread *)(void *)((char *)thread - offsetof(X86Thread, thread)) : NULL;
}

static void lock_process(void) {
    pthread_mutex_lock(&worker.lock);
    holding = 1;
}

static void unlock_process(void) {
    holding = 0;
    pthread_mutex_unlock(&worker.lock);
}

static void reset_shadow(int polling) {
    x86_shadow_reset_with_polling(worker.shadow, polling);
    worker.polling = polling;
}

// ---- The engine's host (shadow_x86_64.h) ----------------------------------------------------------

static void lock_memory(void *context) {
    (void)context;
    if (!holding && !memory_depth++) pthread_mutex_lock(&worker.lock);
}

static void unlock_memory(void *context) {
    (void)context;
    if (!holding && !--memory_depth) pthread_mutex_unlock(&worker.lock);
}

// Ends the process as killed by Linux signal `signal`.
static _Noreturn void terminate_by_signal(int signal) {
    gdb_rsp_on_exit(darwin_guest_process(), signal); // a debugger's session hears of it (engine/shadow/gdb_rsp.h)
    darwin_guest_process()->host->proc->default_action(signal);
    _exit(128 + signal);
}

static void end_thread(X86Thread *thread, int status);

// X86ShadowHost.safe_point: the thread takes its signals, or the fault of its guest code; or it ends,
// when another thread's execve ends it (kernel_exec_end_threads).
static void deliver_signal(X86ThreadState *state, const X86ShadowSignal *event) {
    X86Thread *thread = of_state(state);
    KernelTask *task = &thread->thread.task;
    if (event && !event->precise) {
        fprintf(stderr, "vmia: x86-64 fault inside translated code at address %#llx\n",
                (unsigned long long)event->address);
        terminate_by_signal(event->signal);
    }
    GuestContext regs;
    x86_shadow_save_context(&regs, state);
    lock_process();
    kernel_current = task;
    task->regs = &regs;
    if (event) {
        X86ShadowSignal fault = *event;
        x86_shadow_fault_context(&regs, &fault);
        size_t index;
        if (fault.signal == 7 && fault.code == 2 && mm_find_region(&worker.memory, fault.address, &index) &&
            !(worker.memory.regions[index].permissions & (GUEST_READ | GUEST_WRITE | GUEST_EXEC))) {
            // Darwin can report BUS_ADRERR on a protected mapping, where Linux reports
            // SEGV_ACCERR.
            fault.signal = 11;
            fault.code = 2;
            regs.error |= 1;
        }
        kernel_signal_fault(task, fault.signal, fault.code, fault.address);
    } else {
        kernel_signal_deliver(task);
    }
    kernel_signal_park(task, &regs); // a tracer's stop
    task->regs = NULL;
    if (task->exiting) end_thread(thread, 0); // another thread's execve ends it
    unlock_process();
    x86_shadow_load_context(state, &regs);
}

static const DarwinX86ShadowHost shadow_host = {
    .safe_point = deliver_signal, .lock_memory = lock_memory, .unlock_memory = unlock_memory};

// DarwinSignalEngine.interrupt: the thread stops at its next safe point for the signals it can
// take now, and a snapshot's freeze (kernel_signal_freeze), even in a loop that makes no system call.
static void interrupt_guest(void *context) { darwin_x86_shadow_interrupted(context); }

// SIGFPE is the engine's, besides the faults every engine takes (darwin_guest.h).
static const DarwinSignalEngine signal_engine = {.host_signals = 1u << (SIGFPE - 1), .interrupt = interrupt_guest};

// ---- The process's engine (darwin_guest.h) --------------------------------------------------------

// execve's (DarwinGuestEngine.build, .replace): the new program in an address space of its own,
// built once the other threads are gone, which takes the old one's place past the point of no
// return; the calling thread starts it as the call ends.
static int build_program(KernelProgram *program) {
    worker.exec_memory = (GuestMemory){.page_size = worker.memory.page_size, .objects = worker.memory.objects};
    worker.exec_space = (DarwinX86Memory){0};
    int error = darwin_x86_memory_init(&worker.exec_space, &worker.exec_memory);
    if (!error && darwin_x86_program_load(&worker.exec_space, program, &worker.model, &worker.exec_entry,
                                          &worker.exec_stack))
        error = -LINUX_ENOMEM;
    if (error) darwin_x86_memory_destroy(&worker.exec_space);
    return error;
}

static int replace_program(KernelProgram *program) {
    (void)program;
    reset_shadow(worker.polling);
    darwin_x86_memory_destroy(&worker.space);
    worker.memory = worker.exec_memory;
    worker.space = worker.exec_space;
    worker.space.space.memory = &worker.memory;
    worker.space.space.context = &worker.space;
    worker.exec_space = (DarwinX86Memory){0};
    X86Thread *thread = running();
    if (thread) thread->clear_tid = 0;
    worker.exec_pending = 1;
    return 0;
}

// The engine's translations stay as they are across the host's fork, which copies them.
static void before_fork(void) { x86_shadow_lock(worker.shadow); }

static void after_fork(int child) {
    if (child) {
        x86_shadow_thread_alone(worker.shadow, darwin_x86_shadow_current());
        forked_child = 1;
    }
    x86_shadow_unlock(worker.shadow);
}

// An inline vfork's execve is the AArch64 engine's only (fixed_native.c); this one forks.
static void forked(void) {}

static const DarwinGuestEngine engine = {
    .machine = GUEST_X86_64, .abi = &guest_abi_x86_64, .build = build_program, .replace = replace_program, .forked = forked,
    .before_fork = before_fork, .after_fork = after_fork,
};

// ---- Threads ----------------------------------------------------------------------------------------

static void *start_thread(void *argument) {
    X86Thread *thread = argument;
    if (darwin_x86_shadow_thread_stacks(&thread->state, &thread->stacks)) _exit(126);
    darwin_guest_thread_enter(&thread->thread);
    kernel_current = &thread->thread.task;
    // The clone that made it writes its tid words under the process lock before it returns.
    lock_process();
    if (kernel_signal_deliverable(&thread->thread.task)) x86_shadow_request_safe_point(&thread->state);
    unlock_process();
    if (!sigsetjmp(thread->exit, 0)) darwin_x86_shadow_run_thread(&thread->state);
    darwin_x86_shadow_release_stacks(&thread->stacks);
    free(thread);
    return NULL;
}

// GUEST_CLONE_THREAD (core/task/sys_task.h): core writes the tid words.
static int64_t clone_thread(KernelTask *current, const uint64_t args[6]) {
    X86Thread *parent = running();
    if (!parent || !args[1]) return -LINUX_EINVAL;
    X86Thread *child = NULL;
    if (posix_memalign((void **)&child, 64, sizeof(*child))) return -LINUX_ENOMEM;
    memset(child, 0, sizeof(*child));
    kernel_task_clone(&child->thread.task, current);
    child->clear_tid = args[0] & KERNEL_CLONE_CHILD_CLEARTID ? args[3] : 0;
    x86_shadow_thread_clone(&child->state, &parent->state, NULL, args[1]);
    if (args[0] & KERNEL_CLONE_SETTLS) child->state.fs_base = args[4];
    child->thread.tid = (int32_t)args[5]; // the table's (kernel_clone_task)
    pthread_t host;
    int error = darwin_guest_create_host_thread(&host, start_thread, child);
    if (error) {
        darwin_guest_thread_detach(&child->thread);
        free(child);
        return -linux_errno_from_posix(error);
    }
    darwin_guest_thread_attach(&child->thread, host);
    pthread_detach(host);
    ++worker.threads;
    // Translated code checks for safe points once another thread can ask for one.
    if (!worker.polling) reset_shadow(1);
    return kernel_gettid(&child->thread.task);
}

// The calling thread's guest thread ends with `status`, the process with it when it was the last.
static void end_thread(X86Thread *thread, int status) {
    uint64_t address = thread->clear_tid;
    uint32_t zero = 0;
    if (address && !guest_copy_out(&worker.memory, address, &zero, sizeof(zero)))
        darwin_futex_wake_word(&worker.memory, address, 1);
    darwin_guest_thread_detach(&thread->thread);
    if (!--worker.threads) {
        gdb_rsp_on_exit(darwin_guest_process(), (status & 0xff) << 8);
        darwin_guest_on_exit(status);
        _exit(status);
    }
    x86_shadow_thread_exit(&thread->state);
    unlock_process();
    siglongjmp(thread->exit, 1);
}

// ---- System calls -----------------------------------------------------------------------------------

static int64_t operation(KernelTask *current, GuestOperation op, const uint64_t args[6]) {
    switch (op) {
    case GUEST_ARCH_PRCTL: return x86_shadow_arch_prctl(&running()->state, args[0], args[1]);
    case GUEST_THREAD_BASES:
        x86_shadow_thread_bases(&running()->state, (int)args[0], (uint64_t *)(uintptr_t)args[1]);
        return 0;
    case GUEST_CLONE_THREAD: return clone_thread(current, args);
    case GUEST_SET_TID_ADDRESS:
        running()->clear_tid = args[0];
        return kernel_gettid(current);
    case GUEST_MMAP: case GUEST_MUNMAP: case GUEST_MPROTECT: case GUEST_MREMAP: case GUEST_MSYNC:
    case GUEST_MADVISE: case GUEST_MINCORE: case GUEST_BRK:
        return darwin_x86_memory_call(&worker.space, darwin_guest_host.files, op, args);
    default: return darwin_guest_host.operation(current, op, args);
    }
}

static int mmap_noreplace_collision(const uint64_t args[6]) {
    return darwin_x86_mmap_noreplace_collision(&worker.space, args);
}

// A fork child goes on where its parent's call returns: with the stack and TLS clone gave it.
static void fork_child_returns(X86Thread *thread, const GuestSyscall *call, GuestContext *regs) {
    pthread_mutex_init(&worker.lock, NULL);
    pthread_mutex_lock(&worker.lock);
    worker.threads = 1;
    reset_shadow(1);
    KernelCloneArgs request = {0};
    if (call->number == 56) kernel_clone_decode(GUEST_X86_64, call->args, &request);
    else if (call->number == 435)
        kernel_clone3_decode(&worker.memory, guest_abi_x86_64.task_size, call->args[0], call->args[1], &request);
    thread->clear_tid = request.flags & KERNEL_CLONE_CHILD_CLEARTID ? request.child_tid : 0;
    if (request.stack) guest_abi_x86_64.set_stack_pointer(regs, request.stack);
    if (request.flags & KERNEL_CLONE_SETTLS) thread->state.fs_base = request.tls;
    darwin_guest_after_fork_ready();
}

// The engine's system calls (engine/shadow/x86_64.h).
uintptr_t x86_shadow_host_syscall(X86ThreadState *state, uint64_t next_rip) {
    X86Thread *thread = of_state(state);
    KernelTask *task = &thread->thread.task;
    state->saved_rip = next_rip;
    GuestContext regs;
    x86_shadow_save_context(&regs, state);
    GuestSyscall call = {
        .number = state->saved_rax,
        .args = {state->saved_rdi, state->saved_rsi, state->saved_rdx, state->saved_r10, state->saved_r8,
                 state->saved_r9},
        .regs = &regs,
    };
    lock_process();
    GuestSyscallResult result = linux_x86_64_syscall(task, &worker.host, &call);
    if (forked_child) {
        forked_child = 0;
        fork_child_returns(thread, &call, &regs);
    }
    if (result.exited) {
        if (result.exited == GUEST_EXIT_PROCESS) {
            gdb_rsp_on_exit(darwin_guest_process(), (int)(result.value & 0xff) << 8);
            darwin_guest_on_exit((int)result.value);
            _exit((int)result.value);
        }
        end_thread(thread, (int)result.value);
    }
    // execve replaced the program: the thread's state is the new program's, at its entry, and the
    // call ends as any other in those registers (a tracer's exit stop sees them).
    if (worker.exec_pending) {
        worker.exec_pending = 0;
        x86_shadow_thread_exit(state);
        x86_shadow_thread_init(worker.shadow, state, state->dispatch_sp, worker.exec_entry.value,
                               worker.exec_stack.value);
        x86_shadow_save_context(&regs, state);
    }
    task->regs = &regs;
    if (kernel_syscall_exit(task, call.number, result.value)) kernel_signal_park(task, &regs); // a tracer's stop
    kernel_lock_release(task);
    task->regs = NULL;
    // Another thread's execve ends this one (kernel_exec_end_threads), or its own failed past the
    // point of no return.
    if (task->exiting) end_thread(thread, 0);
    x86_shadow_load_context(state, &regs);
    unlock_process();
    return x86_shadow_continue(state);
}

// ---- Snapshots (core/snapshot/snapshot.h, refactor/11-snapshot.md) -------------------------------
//
// Taking one: the supervisor hands the first process's worker the instance's commands on
// WORKER_CONTROL_FD, which darwin_guest.c answers (darwin_guest_serve_control): it stops every guest
// thread at its next safe point (deliver_signal, x86_64_shadow_syscall's end) and writes what this
// engine keeps of the process (snapshot_engine). Restoring one: the supervisor gives the snapshot on
// WORKER_RESTORE_FD; the process goes on with its pid, its threads' tids and their registers. The
// address space is laid out as on every host (memory_x86_64.h), so a snapshot the Linux or Windows
// x86-64 worker took restores here, and the other way round.

static X86Thread *of_task(KernelTask *task) {
    return (X86Thread *)(void *)((char *)task - offsetof(X86Thread, thread) - offsetof(DarwinGuestThread, task));
}

static void snapshot_thread_state(void *context, KernelTask *task, uint64_t *tls, uint64_t *clear_child_tid) {
    (void)context;
    X86Thread *thread = of_task(task);
    *tls = thread->state.fs_base;
    *clear_child_tid = thread->clear_tid;
}

static MmSpace snapshot_memory(void *context) {
    (void)context;
    return worker.space.space;
}

static void snapshot_heap(void *context, uint64_t *start, uint64_t *brk) {
    (void)context;
    *start = worker.space.brk_start;
    *brk = worker.space.brk;
}

static const DarwinSnapshotEngine snapshot_engine = {
    .thread_state = snapshot_thread_state, .memory = snapshot_memory, .heap = snapshot_heap,
    .cpu = &worker.model, .isa = &worker.policy.isa};

// KernelSnapshotRestore.thread: a thread of the snapshot, whose registers it takes once the engine
// has started (restore_process).
static int restore_thread(KernelSnapshotRestore *restore, const KernelSnapshotThreadRecord *record, KernelTask **task) {
    if (!record->tid || record->tid > INT32_MAX) return -LINUX_EINVAL;
    X86Thread *thread = NULL;
    if (posix_memalign((void **)&thread, 64, sizeof(*thread))) return -LINUX_ENOMEM;
    memset(thread, 0, sizeof(*thread));
    int error = kernel_snapshot_threads_add(restore->host, thread, record);
    if (error) {
        free(thread);
        return error;
    }
    thread->thread.tid = (int32_t)record->tid;
    thread->clear_tid = record->clear_child_tid;
    thread->state.fs_base = record->tls;
    *task = &thread->thread.task;
    return 0;
}

// Restores the snapshot `image` holds into the empty process, starts the engine for the CPU it
// recorded, and every thread of it but the first, which it returns for the calling host thread to
// run. NULL, or what failed in *failure.
static X86Thread *restore_process(int image, const char **failure) {
    struct stat status;
    void *data = MAP_FAILED;
    if (!fstat(image, &status) && S_ISREG(status.st_mode) && status.st_size > 0)
        data = mmap(NULL, (size_t)status.st_size, PROT_READ, MAP_PRIVATE, image, 0);
    close(image);
    *failure = "cannot read the snapshot";
    if (data == MAP_FAILED) return NULL;
    GuestCpuModel host;
    *failure = "cannot read the host CPU's features";
    if (guest_cpu_host(GUEST_X86_64, &host)) return NULL;
    MmSpace space = worker.space.space;
    KernelSnapshotRestoredThreads threads = {0};
    KernelSnapshotRestore restore = {.memory = &space, .host_cpu = &host, .translator = &x86_isa_translator,
                                     .thread = restore_thread, .host = &threads};
    darwin_guest_checkpoint_restore(&restore);
    int error = kernel_snapshot_restore(&restore, data, (size_t)status.st_size);
    munmap(data, (size_t)status.st_size);
    if (error || !threads.count) {
        static char message[sizeof(restore.message) + 32];
        snprintf(message, sizeof(message), "cannot restore the snapshot: %s",
                 error ? restore.message : "it has no thread");
        *failure = message;
        return NULL;
    }
    kernel_snapshot_restore_release(&restore);
    worker.model = restore.cpu;
    x86_insn_policy_set_cpu(&worker.policy, &worker.model, &restore.isa);
    worker.space.brk_start = restore.brk_start;
    worker.space.brk = restore.brk;
    KernelProcess *process = darwin_guest_process();
    *failure = "cannot configure Linux x86-64 signal frames";
    if (kernel_signal_set_cpu(process, &worker.model)) return NULL;
    if ((*failure = darwin_x86_shadow_init(&worker.memory, &worker.policy, &shadow_host, &worker.shadow))) return NULL;
    darwin_guest_set_signal_engine(&signal_engine);
    // Each thread takes its registers, now that the engine knows the CPU's vector state.
    *failure = "cannot restore the snapshot: a thread's registers do not fit this CPU";
    for (size_t i = 0; i < threads.count; ++i) {
        X86Thread *thread = threads.threads[i].thread;
        if (x86_shadow_thread_restore(worker.shadow, &thread->state, NULL, threads.threads[i].regs,
                                      threads.threads[i].regs_size, thread->state.fs_base))
            return NULL;
    }
    // The bootstrap thread (main) gives way to the snapshot's first, which this host thread runs.
    X86Thread *first = threads.threads[0].thread;
    darwin_guest_thread_detach(&main_thread.thread);
    darwin_guest_thread_attach(&first->thread, pthread_self());
    darwin_guest_thread_enter(&first->thread);
    kernel_current = &first->thread.task;
    worker.threads = (unsigned)threads.count;
    if (threads.count > 1) reset_shadow(1); // translated code checks for safe points
    *failure = "cannot start a thread of the snapshot";
    for (size_t i = 1; i < threads.count; ++i) {
        X86Thread *thread = threads.threads[i].thread;
        pthread_t host_thread;
        if (darwin_guest_create_host_thread(&host_thread, start_thread, thread)) return NULL;
        darwin_guest_thread_attach(&thread->thread, host_thread);
        pthread_detach(host_thread);
    }
    kernel_snapshot_threads_release(&threads);
    *failure = "cannot resume the restored process in its instance";
    if (darwin_guest_checkpoint_restored()) return NULL;
    *failure = NULL;
    return first;
}

// ---- The process's first program ----------------------------------------------------------------

// The switches this worker takes (core/util/debug_options.h): the engine's, the debugger's and its
// engine host's. Its launcher lists the same (host/darwin/launch.c).
static const DebugOptionInfo *const debug_tables[] = {x86_shadow_debug_options, gdb_rsp_debug_options,
                                                      darwin_x86_debug_options, NULL};

int main(void) {
    static WorkerSpec spec;
    const char *refused = darwin_worker_start(&spec, debug_tables);
    if (refused) return report(refused);
    // Every process is one of an instance (host/darwin/instance.c), whose supervisor started it.
    if (fcntl(WORKER_BROKER_FD, F_GETFD) < 0 || fcntl(WORKER_LIFETIME_FD, F_GETFD) < 0)
        return report("worker requires its instance");
    // The first process of a named instance can be snapshotted (its control channel), and a restored
    // one may be again: either keeps to what a snapshot records.
    int control = fcntl(WORKER_CONTROL_FD, F_GETFD) < 0 ? -1 : WORKER_CONTROL_FD;
    int restoring = spec.restore;
    if (restoring && fcntl(WORKER_RESTORE_FD, F_GETFD) < 0) return report("a restore without its snapshot");
    if (control >= 0 || restoring) darwin_guest_set_checkpointable();
    pthread_mutexattr_t attributes;
    if (pthread_mutexattr_init(&attributes)) return report("cannot initialize the process lock");
    int lock_error = pthread_mutexattr_setpolicy_np(&attributes, PTHREAD_MUTEX_POLICY_FAIRSHARE_NP);
    if (!lock_error) lock_error = pthread_mutex_init(&worker.lock, &attributes);
    pthread_mutexattr_destroy(&attributes);
    if (lock_error) return report("cannot initialize the process lock");
    const char *failure = x86_shadow_configure(spec.insn_policy, spec.cpu, &worker.policy,
                                               &worker.model);
    if (failure) return report(failure);
    worker.memory.page_size = guest_abi_x86_64.page_size;
    if ((size_t)getpagesize() != worker.memory.page_size) return report("Darwin x86_64 must provide 4 KiB pages");
    if (darwin_x86_memory_init(&worker.space, &worker.memory)) return report("cannot reserve the guest address space");

    // The process's first thread, before any other runs.
    main_thread.thread = (DarwinGuestThread){.task = {.process = darwin_guest_process()}, .tid = (int32_t)getpid()};
    darwin_guest_thread_attach(&main_thread.thread, pthread_self());
    darwin_guest_thread_enter(&main_thread.thread);
    kernel_current = &main_thread.thread.task;
    worker.threads = 1;
    lock_process();
    if (darwin_guest_init(&worker.memory, NULL, WORKER_BROKER_FD, &engine, &worker.lock, restoring))
        return report("cannot initialize the guest process");
    darwin_worker_forget_egress(&spec);
    worker.host = darwin_guest_host;
    worker.host.operation = operation;
    worker.host.mmap_noreplace_collision = mmap_noreplace_collision;
    KernelProcess *process = darwin_guest_process();

    X86Thread *first = &main_thread;
    if (restoring) {
        if (!(first = restore_process(WORKER_RESTORE_FD, &failure))) return report(failure);
    } else {
        if (kernel_signal_set_cpu(process, &worker.model)) return report("cannot configure Linux x86-64 signal frames");
        KernelProgram program;
        int error = darwin_guest_first_program(spec.argv.count, (char *const *)spec.argv.items, spec.env.count,
                                               (char *const *)spec.env.items, &program);
        if (error) {
            fprintf(stderr, "vmia: cannot run %s (Linux errno %d)\n", spec.argv.items[0], -error);
            return 126;
        }
        GuestAddress entry, stack;
        failure = darwin_x86_program_load(&worker.space, &program, &worker.model, &entry, &stack);
        if (!failure) darwin_guest_show_program(&program);
        kernel_program_release(&program);
        if (failure) return report(failure);
        if ((failure = darwin_x86_shadow_init(&worker.memory, &worker.policy, &shadow_host, &worker.shadow)))
            return report(failure);
        darwin_guest_set_signal_engine(&signal_engine);
        darwin_x86_shadow_start(&main_thread.state, entry.value, stack.value);
    }
    if (darwin_x86_shadow_thread_stacks(&first->state, &first->stacks))
        return report("cannot allocate the x86-64 thread stacks");
    if (control >= 0 && darwin_guest_serve_control(control, &snapshot_engine))
        return report("cannot start the control channel's thread");
    // A restored thread takes the signals that were pending as it was saved.
    if (kernel_signal_deliverable(&first->thread.task)) x86_shadow_request_safe_point(&first->state);
    unlock_process();
    // The first thread ends before the others: its host thread ends here, and the process with
    // the last.
    if (sigsetjmp(first->exit, 0)) pthread_exit(NULL);
    darwin_x86_shadow_run_thread(&first->state);
}

// The macOS x86-64 worker: the x86_64 slice of the universal `vmia`, which Rosetta runs on Apple
// Silicon and an Intel Mac runs natively, started as a worker of an
// instance (host/darwin/launch.c, instance_role; its supervisor is host/darwin/instance.c). One
// guest process, whose x86-64 code the shadow engine translates (engine/shadow/x86_64.c, hosted by
// shadow_x86_64.c); the kernel layer is every macOS worker's, darwin_guest.c over core/. Mirror:
// worker/darwin_aarch64.c, host/darwin/fixed_native.c.
//
// The process's locks are core's: the dispatcher takes what each system call's
// class needs and lets go of it where the call sleeps; a thread takes the SIGNAL class to take its
// signals, to start (after its creator's clone) and to end. The engine reads guest code under the
// address space's read side (lock_memory), unless its thread holds the address space already; the
// engine's own state is under its own lock (x86_shadow_lock).
#include "../host/darwin/audio_aq.h"
#include "display/gui_darwin.h"
#include "../host/darwin/darwin_guest.h"
#include "../host/darwin/gles_cgl.h"
#include "core/audio/dsp.h"
#include "core/gpu/virtgpu.h"
#include "core/instance/instance.h"
#include "../host/darwin/guest_futex.h"
#include "../host/darwin/instance.h"
#include "../host/darwin/memory_x86_64.h"
#include "../host/darwin/process.h"
#include "../host/darwin/program_x86_64.h"
#include "../host/darwin/shadow_x86_64.h"
#include "host/posix/pty_bridge.h"
#include "../host/darwin/snapshot_gate.h"
#include "../host/darwin/worker_start.h"
#include "../abi/guest_abi.h"
#include "../abi/x86_64/unmap_exit.h"
#include "../engine/shadow/gdb_rsp.h"
#include "host/posix/errno_map.h"
#include "host/posix/host_file.h"
#include "host/posix/snapshot_session.h"
#include "host/posix/handoff.h"
#include "core/instance/launch.h"
#include "core/util/debug_options.h"
#include "engine/shadow/x86_64.h"
#include "core/task/cred.h"
#include "core/task/guest_thread.h"
#include "core/task/signal.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_process.h"
#include "core/task/sys_exec.h"
#include "darwin_cross_engine.h"
#include "wasm32_guest.h"
#include "core/task/sys_signal.h"
#include "core/task/sys_task.h"
#include "core/task/seccomp.h"
#include "core/task/task.h"
#include "core/snapshot/snapshot.h"
#include "core/snapshot/session_coord.h"
#include "core/snapshot/http_source.h"
#include "core/snapshot/lazy.h"
#include "core/instance/instance.h"
#include "core/instance/process_table.h"
#include "host/posix/postcopy_tcp.h"
#include "host/posix/snapshot_lazy.h"
#include "arch/x86_64/insn_isa.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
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
    unsigned threads;     // live guest threads, under the process's SIGNAL locks
    int polling;          // the engine checks for safe points (more than one thread ever)
    int exec_pending;     // execve replaced the program: the call ends in its registers
    GuestAddress exec_entry, exec_stack;
    GuestMemory exec_memory;    // the new program's, built (build_program) and not yet the process's
    DarwinX86Memory exec_space;
    SnapshotLazy *lazy;
    SnapshotSource lazy_source;
    SnapshotLazyOps lazy_ops;
    SnapshotSequentialPrefetch lazy_prefetch_state;
    SnapshotPrefetchPolicy lazy_prefetch;
    PosixSnapshotLazyHost *lazy_host;
    PosixSnapshotFileSource *lazy_file;
    SnapshotHttpSource *lazy_http;
    DarwinGui *gui;
    KernelSnapshotDeviceInbox dev_inbox;
} worker;

static _Alignas(64) X86Thread main_thread;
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

static void reset_shadow(int polling) {
    x86_shadow_reset_with_polling(worker.shadow, polling);
    worker.polling = polling;
}

// ---- The engine's host (shadow_x86_64.h) ----------------------------------------------------------

// The engine reads guest code under the address space's read side, the lock the dispatcher holds
// for writing while a system call changes the address space. A thread inside a system call whose
// class keeps the address space as it is (KERNEL_HELD_MEMORY) takes nothing: a read lock of `mm`
// after `files` would be out of order. Whether it holds one does not change between a lock and its
// unlock. As host/win32/shadow_x86_64.c's.
static int holds_memory(void) {
    const KernelTask *task = kernel_current;
    return task && (task->locks_held & KERNEL_HELD_MEMORY);
}

static void lock_memory(void *context) {
    (void)context;
    if (!holds_memory()) kernel_rwlock_read_lock(&darwin_guest_process()->locks.mm);
}

static void unlock_memory(void *context) {
    (void)context;
    if (!holds_memory()) kernel_rwlock_read_unlock(&darwin_guest_process()->locks.mm);
}

static int try_lock_memory(void *context) {
    (void)context;
    return holds_memory() || kernel_rwlock_try_read_lock(&darwin_guest_process()->locks.mm);
}

// Ends the process as killed by Linux signal `signal`.
static _Noreturn void terminate_by_signal(int signal) {
    darwin_guest_process()->host->proc->default_action(signal);
    _exit(128 + signal);
}

static const KernelThreadHost thread_host;

// X86ShadowHost.safe_point: core's (kernel_thread_safe_point), with the fault of the thread's guest
// code, if any.
static void deliver_signal(X86ThreadState *state, const X86ShadowSignal *event) {
    X86Thread *thread = of_state(state);
    KernelTask *task = &thread->thread.task;
    GuestContext regs;
    x86_shadow_save_context(&regs, state);
    kernel_current = task;
    KernelGuestFault fault = {0};
    if (event) {
        X86ShadowSignal raised = *event;
        if (raised.precise) x86_shadow_fault_context(&regs, &raised);
        else
            fprintf(stderr, "vmia: x86-64 fault inside translated code at address %#llx\n",
                    (unsigned long long)raised.address);
        fault = (KernelGuestFault){.signal = raised.signal, .code = raised.code, .address = raised.address,
                                   .precise = raised.precise};
        size_t index;
        lock_memory(NULL);
        if (fault.signal == 7 && fault.code == 2 && mm_find_region(&worker.memory, fault.address, &index) &&
            !(guest_region_at(&worker.memory, index)->permissions & (GUEST_READ | GUEST_WRITE | GUEST_EXEC))) {
            // Darwin can report BUS_ADRERR on a protected mapping, where Linux reports
            // SEGV_ACCERR.
            fault.signal = 11;
            fault.code = 2;
            regs.error |= 1;
        }
        unlock_memory(NULL);
    }
    kernel_thread_safe_point(&thread_host, task, &regs, event ? &fault : NULL);
    x86_shadow_load_context(state, &regs);
}

static const DarwinX86ShadowHost shadow_host = {
    .safe_point = deliver_signal, .lock_memory = lock_memory, .unlock_memory = unlock_memory,
    .try_lock_memory = try_lock_memory};

// DarwinSignalEngine.interrupt: the thread stops at its next safe point for the signals it can
// take now, and a snapshot's freeze (kernel_signal_freeze), even in a loop that makes no system
// call: the engine steers it out of translated code (x86_shadow_steer), as Linux's does.
static void interrupt_guest(void *context) { darwin_x86_shadow_interrupted(context); }

// SIGFPE is the engine's, besides the faults every engine takes (darwin_guest.h).
static const DarwinSignalEngine signal_engine = {.host_signals = 1u << (SIGFPE - 1), .interrupt = interrupt_guest};

// ---- The process's engine (darwin_guest.h) --------------------------------------------------------

// execve's (DarwinGuestEngine.build, .replace): the new program in an address space of its own,
// built once the other threads are gone, which takes the old one's place past the point of no
// return; the calling thread's call ends in its registers.
static int build_program(KernelProgram *program) {
    worker.exec_memory = (GuestMemory){.page_size = worker.memory.page_size, .objects = worker.memory.objects};
    worker.exec_space = (DarwinX86Memory){0};
    int error = darwin_x86_memory_init(&worker.exec_space, &worker.exec_memory);
    if (!error && darwin_x86_program_load(&worker.exec_space, darwin_guest_process()->instance, program,
                                          &worker.model, &worker.exec_entry, &worker.exec_stack))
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
        darwin_snapshot_gate_forked();
        forked_child = 1;
    }
    x86_shadow_unlock(worker.shadow);
}

// An inline vfork's execve is the AArch64 engine's only (fixed_native.c); this one forks.
static void forked(void) {}

static const HostMem host_mem;
static const HostTask host_task;

static const DarwinGuestEngine engine = {
    .machine = GUEST_X86_64, .abi = &guest_abi_x86_64, .build = build_program, .replace = replace_program,
    .forked = forked,
    .before_fork = before_fork, .after_fork = after_fork, .mem = &host_mem, .task = &host_task,
};

// ---- Threads ----------------------------------------------------------------------------------------

static void *start_thread(void *argument) {
    X86Thread *thread = argument;
    if (darwin_x86_shadow_thread_stacks(&thread->state, &thread->stacks)) _exit(126);
    darwin_guest_thread_enter(&thread->thread);
    kernel_current = &thread->thread.task;
    // The clone that made it writes its tid words under its ALL locks before it returns, which
    // the SIGNAL class waits for.
    kernel_lock_acquire(&thread->thread.task, KSYS_LOCK_SIGNAL);
    if (kernel_signal_deliverable(&thread->thread.task)) x86_shadow_request_safe_point(&thread->state);
    kernel_lock_release(&thread->thread.task);
    if (!sigsetjmp(thread->exit, 0)) darwin_x86_shadow_run_thread(&thread->state);
    darwin_x86_shadow_release_stacks(&thread->stacks);
    free(thread);
    return NULL;
}

// HostTask.clone_thread (core/host.h): core writes the tid words.
static int64_t clone_thread(KernelTask *current, const uint64_t args[6]) {
    X86Thread *parent = running();
    if (!parent || !args[1]) return -LINUX_EINVAL;
    X86Thread *child = NULL;
    if (posix_memalign((void **)&child, 64, sizeof(*child))) return -LINUX_ENOMEM;
    memset(child, 0, sizeof(*child));
    kernel_task_clone(&child->thread.task, current, 1);
    int files_error = kernel_task_clone_files(&child->thread.task, current, args[0]);
    if (files_error) {
        kernel_task_release(&child->thread.task);
        free(child);
        return files_error;
    }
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
// With its task's SIGNAL locks held, which it lets go of: the thread list and worker.threads are
// theirs.
static void end_thread(X86Thread *thread, int status) {
    uint64_t address = thread->clear_tid;
    uint32_t zero = 0;
    if (address && !guest_copy_out(&worker.memory, address, &zero, sizeof(zero)))
        darwin_futex_wake_word(darwin_guest_futex_table(thread->thread.task.process), &worker.memory,
                               address, 1);
    darwin_guest_thread_detach(&thread->thread);
    if (!--worker.threads) {
        darwin_guest_on_exit(status);
        _exit(status);
    }
    x86_shadow_thread_exit(&thread->state);
    kernel_lock_release(&thread->thread.task);
    siglongjmp(thread->exit, 1);
}

static X86Thread *thread_of_task(KernelTask *task) {
    return (X86Thread *)(void *)((char *)task - offsetof(X86Thread, thread.task));
}

// KernelThreadHost (core/task/guest_thread.h): how a thread of this worker ends, or its process. Its
// one guest process is the host process's (no KernelInprocess), and a vfork child is a host fork.
__attribute__((noreturn)) static void thread_exit(KernelTask *task, int status) {
    kernel_lock_acquire(task, KSYS_LOCK_SIGNAL); // as end_thread wants
    end_thread(thread_of_task(task), status);
    abort(); // end_thread does not return
}

__attribute__((noreturn)) static void process_exit(KernelTask *task, int status) {
    gdb_rsp_on_exit(task->process, (status & 0xff) << 8); // a debugger's session hears of it
    darwin_guest_on_exit(status);
    _exit(status);
}

__attribute__((noreturn)) static void process_dies(KernelTask *task, int signal) {
    (void)task;
    terminate_by_signal(signal);
}

static KernelInprocess *const no_inprocess = NULL;

static const KernelThreadHost thread_host = {.inprocess = &no_inprocess,
                                             .thread_exit = thread_exit,
                                             .process_exit = process_exit,
                                             .process_dies = process_dies,
                                             .dying = gdb_rsp_on_exit};

// ---- System calls -----------------------------------------------------------------------------------

// The engine's part of the process's Host (core/host.h, DarwinGuestEngine.mem and .task): its address
// space (memory_x86_64.h) and its threads' registers; the rest is darwin_guest.c's.

static MmSpace guest_space(void) { return darwin_x86_memory_view(&worker.space); }

static int64_t mem_map(KernelTask *task, const uint64_t args[6]) {
    return darwin_x86_map(&worker.space, kernel_task_files(task)->table, args);
}
static int64_t mem_map_aligned(KernelTask *task, const uint64_t args[6], uint64_t alignment) {
    (void)task;
    return darwin_x86_map_aligned(&worker.space, args, alignment);
}
static int64_t mem_unmap(KernelTask *task, uint64_t address, uint64_t size) {
    (void)task;
    MmSpace space = guest_space();
    return mm_unmap(&space, address, size);
}
static int64_t mem_protect(KernelTask *task, uint64_t address, uint64_t size, uint64_t prot) {
    (void)task;
    MmSpace space = guest_space();
    return mm_protect(&space, address, size, prot);
}
static int64_t mem_remap(KernelTask *task, const uint64_t args[6]) {
    (void)task;
    return darwin_x86_remap(&worker.space, args);
}
static int64_t mem_advise(KernelTask *task, uint64_t address, uint64_t size, uint64_t advice) {
    (void)task;
    MmSpace space = guest_space();
    return mm_advise(&space, address, size, advice);
}
static int64_t mem_mincore(KernelTask *task, uint64_t address, uint64_t size, uint64_t vector) {
    (void)task;
    MmSpace space = guest_space();
    return mm_mincore(&space, address, size, vector);
}
static int64_t mem_sync(KernelTask *task, uint64_t address, uint64_t size, uint64_t flags) {
    (void)task;
    MmSpace space = guest_space();
    return mm_sync(&space, address, size, flags);
}
static uint64_t mem_brk(KernelTask *task, uint64_t address) {
    (void)task;
    return darwin_x86_brk(&worker.space, address);
}
static int mem_noreplace_collision(KernelTask *task, const uint64_t args[6]) {
    (void)task;
    return darwin_x86_mmap_noreplace_collision(&worker.space, args);
}

static int64_t task_set_tid_address(KernelTask *task, uint64_t address) {
    thread_of_task(task)->clear_tid = address; // core/ answers with the guest tid
    return 0;
}
static int64_t task_arch_prctl(KernelTask *task, uint64_t code, uint64_t address) {
    return x86_shadow_arch_prctl(&thread_of_task(task)->state, code, address);
}
static void task_thread_bases(KernelTask *task, int set, uint64_t bases[2]) {
    x86_shadow_thread_bases(&thread_of_task(task)->state, set, bases);
}

static const HostMem host_mem = {
    .map = mem_map, .map_aligned = mem_map_aligned, .unmap = mem_unmap, .protect = mem_protect, .remap = mem_remap,
    .advise = mem_advise, .mincore = mem_mincore, .sync = mem_sync, .brk = mem_brk,
    .noreplace_collision = mem_noreplace_collision, .map_file = darwin_guest_map_file,
    .memfd_create = darwin_guest_memfd_create,
};
static const HostTask host_task = {
    .clone_thread = clone_thread, .fork = darwin_guest_fork, .execve = darwin_guest_execve,
    .futex = darwin_guest_futex, .set_tid_address = task_set_tid_address, .arch_prctl = task_arch_prctl,
    .thread_bases = task_thread_bases, .prlimit = darwin_guest_prlimit, .usage = darwin_guest_usage,
};

// A fork child goes on where its parent's call returns: with the stack and TLS clone gave it.
static void fork_child_returns(X86Thread *thread, const GuestSyscall *call, GuestContext *regs) {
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
    (void)darwin_snapshot_gate_start_peer(NULL);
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
    kernel_current = task;
    GuestSyscallResult result = linux_x86_64_syscall(task, &call);
    if (call.number == 11 && result.value == 0 && !result.seccomp_blocked && !result.exited &&
        x86_unmap_exits_thread(task->process->memory, &call))
        result.exited = GUEST_EXIT_THREAD;
    if (forked_child) {
        forked_child = 0;
        fork_child_returns(thread, &call, &regs);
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
    kernel_thread_syscall_end(&thread_host, task, &call, result);
    x86_shadow_load_context(state, &regs);
    return x86_shadow_continue(state);
}

// ---- The process's first program ----------------------------------------------------------------

// The debugging switches (core/util/debug_options.h): the engine's and its host's.
static const DebugOptionInfo worker_debug_options[] = {
    {"shadow-trace", NULL, "report what the engine translates"},
    {"compat-trace", NULL, "with 32-bit code (a build with VMIA_X86_COMPAT_UNICORN): report what it runs"},
    {NULL, NULL, NULL},
};
const DebugOptionInfo *const instance_debug_options[] = {x86_shadow_debug_options, gdb_rsp_debug_options,
                                                         snapshot_session_debug_options, darwin_gui_debug_options,
                                                         worker_debug_options, NULL};
// The x86_64 slice has no App Sandbox: the worker is this executable itself (it enters Seatbelt).
static const char *const sandboxes[] = {"none", NULL};
const RunHost instance_host = {.platform = "linux/amd64", .sandboxes = sandboxes, .empty_root = true, .pack_root = true,
                               .cache_policy = true, .serial = true, .names = true, .detach = true, .exec = true, .snapshot = true,
                               .publish = true, .gui = true, .gui_screen = true, .gpu = true, .audio = true};

// ---- Snapshots (core/snapshot/snapshot.h, host/darwin/snapshot_gate.h) ----------------------------
//
// The first process of an instance with a name has the gate. Its threads park where they reach the
// kernel (kernel_signal_park, at the end of a system call and at a safe point): the freeze kicks
// each of them, and the kick steers one out of translated code (interrupt_guest, x86_shadow_steer),
// so a thread that makes no system call stops too; translated code polls only where several
// threads run, as in any process. The memory is core/mm's, at the
// guest's own addresses (darwin_x86_memory_view); a restore maps it there again, so it fails, saying
// where, where the restoring process has memory of its own.

static void thread_state(void *host, KernelTask *task, KernelSnapshotThread *out) {
    (void)host;
    X86Thread *thread = (X86Thread *)(void *)((char *)task - offsetof(X86Thread, thread.task));
    out->tls = thread->state.fs_base;
    out->gs_base = thread->state.gs_base;
    out->clear_child_tid = thread->clear_tid;
}

static int darwin_extra_save_cb(void *host, SnapshotWriter *out) {
    (void)host;
    if (!worker.gui) return 0;
    KernelSnapshotDevices devs;
    kernel_snapshot_devices_init(&devs);
    KernelSnapshotDevice gui_dev = darwin_gui_snapshot_device(worker.gui);
    int err = kernel_snapshot_devices_add(&devs, &gui_dev);
    if (!err) err = kernel_snapshot_devices_save(&devs, out);
    kernel_snapshot_devices_destroy(&devs);
    return err;
}

static int darwin_extra_section_cb(KernelSnapshotRestore *restore, uint32_t type, uint32_t flags,
                                   SnapshotReader *in) {
    (void)restore;
    (void)flags;
    if (type != SNAPSHOT_DEVICE || !in->size) return 0;
    return kernel_snapshot_device_inbox_push(&worker.dev_inbox, in);
}

static int darwin_restore_devices(KernelSnapshotRestore *restore) {
    if (!worker.dev_inbox.count) return 0;
    KernelProcess *process = darwin_guest_process();
    if (!worker.gui && kernel_snapshot_device_inbox_has_type(&worker.dev_inbox, "display.wayland")) {
        char why[160] = "cannot initialize headless display";
        worker.gui = darwin_gui_start("headless", process->instance, process->files,
                                      debug_option("wayland") != NULL, why, sizeof(why));
    }
    KernelSnapshotDevices devs;
    kernel_snapshot_devices_init(&devs);
    int err = 0;
    if (worker.gui) {
        KernelSnapshotDevice gui_dev = darwin_gui_snapshot_device(worker.gui);
        err = kernel_snapshot_devices_add(&devs, &gui_dev);
    }
    if (!err) {
        err = kernel_snapshot_device_inbox_restore_all(&worker.dev_inbox, &devs, process->files,
                                                       &restore->objects, restore->message,
                                                       sizeof(restore->message));
    }
    kernel_snapshot_devices_destroy(&devs);
    kernel_snapshot_device_inbox_destroy(&worker.dev_inbox);
    return err;
}

// DarwinSnapshotEngine.prepare.
static const char *prepare_snapshot(KernelSnapshotSave *save, MmSpace *memory) {
    *memory = darwin_x86_memory_view(&worker.space);
    save->cpu = &worker.model;
    save->isa = &worker.policy.isa;
    save->brk_start = worker.space.heap_start;
    save->brk = worker.space.brk;
    save->thread_state = thread_state;
    save->read_file_page = darwin_guest_read_page;
    save->extra_save = worker.gui ? darwin_extra_save_cb : NULL;
    save->compress_blocks = 1;
    return NULL;
}

static const DarwinSnapshotEngine snapshot_engine = {.prepare = prepare_snapshot, .diagnostic_fd = STDERR_FILENO};

// KernelSnapshotRestore.thread: a thread of the snapshot, whose registers the engine takes once it
// runs (restore_threads).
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
    thread->thread = (DarwinGuestThread){.task = {.process = darwin_guest_process()}, .tid = (int32_t)record->tid};
    thread->clear_tid = record->clear_child_tid;
    thread->state.fs_base = record->tls;
    *task = &thread->thread.task;
    return 0;
}

static int restore_leader_ready(void *opaque, KernelSnapshotRestore *restore) {
    const WorkerStart *start = opaque;
    int error = darwin_restore_devices(restore);
    if (!error && start && start->standby) error = handoff_exchange("READY\n", 6, 'G');
    if (error == -LINUX_ECANCELED) snprintf(restore->message, sizeof(restore->message), "handoff cancelled");
    return error;
}


// The snapshot at WORKER_RESTORE_FD into the empty process: its memory, files and threads, and the
// CPU it recorded, which the guest is shown and held to. Into *threads, the threads, the first one
// first. NULL, or why not (before any other thread of the guest runs).
static const char *restore_snapshot(const WorkerStart *start, KernelSnapshotRestoredThreads *threads, char *message,
                                    size_t capacity) {
    GuestCpuModel host;
    if (guest_cpu_host(GUEST_X86_64, &host)) return "cannot read the host CPU's features";
    MmSpace memory = darwin_x86_memory_view(&worker.space);
    KernelSnapshotRestore restore = {.memory = &memory, .host_cpu = &host, .translator = &x86_isa_translator,
                                    .remap = start->remap, .thread = restore_thread, .host = threads,
                                    .extra_section = darwin_extra_section_cb,
                                    .open_base_source = snapshot_http_open_base_source};
    int multi = start->restore_member_count > 1;
    Instance *inst = darwin_guest_process()->instance;
    KernelSnapshotCoord *coord = inst ? inst->snapshot_coord : NULL;
    SnapshotSessionSource *sess_src = NULL;
    int error = 0;

    if (multi) {
        if (!coord || start->restore_member >= start->restore_member_count ||
            start->restore_member_count > SNAPSHOT_SESSION_LIMIT)
            return "invalid multi-process session restore parameters";
        sess_src = calloc(1, sizeof(*sess_src));
        if (!sess_src) return "out of memory for session snapshot";

        if (start->restore_url && !strncmp(start->restore_url, "tcp://", 6)) {
            SnapshotPostCopySource *pc_src = calloc(1, sizeof(*pc_src));
            char pc_err[256] = {0};
            if (!pc_src ||
                posix_postcopy_connect_tcp(start->restore_url, &worker.lazy_source, pc_src, pc_err, sizeof(pc_err)) < 0) {
                snprintf(message, capacity, "%s", pc_err[0] ? pc_err : "cannot connect to postcopy server");
                free(pc_src);
                return message;
            }
        } else if (start->restore_url) {
            SnapshotHttpSource *http_src = calloc(1, sizeof(*http_src));
            if (!http_src) { free(sess_src); return "out of memory for HTTP snapshot restore"; }
            int allow_http = strncmp(start->restore_url, "http://", 7) == 0;
            if (snapshot_source_http_init(&worker.lazy_source, http_src, NULL, start->restore_url, allow_http) < 0) {
                snprintf(message, capacity, "cannot open remote snapshot: %s",
                         http_src->last_error[0] ? http_src->last_error : start->restore_url);
                snapshot_source_http_destroy(http_src);
                free(http_src); free(sess_src);
                return message;
            }
            worker.lazy_http = http_src;
        } else {
            PosixSnapshotFileSource *file_src = calloc(1, sizeof(*file_src));
            int fd = dup(WORKER_RESTORE_FD);
            close(WORKER_RESTORE_FD);
            if (!file_src || fd < 0 || posix_snapshot_source_file_init(&worker.lazy_source, file_src, fd) < 0) {
                if (fd >= 0) close(fd);
                free(file_src); free(sess_src);
                return "cannot open session snapshot file";
            }
            worker.lazy_file = file_src;
        }

        if (snapshot_session_read_source(&worker.lazy_source, sess_src) != 1 ||
            start->restore_member >= sess_src->session.members) {
            snapshot_session_source_release(sess_src);
            free(sess_src);
            return "snapshot is not a valid multi-process session";
        }

        // Peers wait until leader finishes restoring PROCESS_TABLE, TMPFS, and shared pipes/PTYs.
        if (start->restore_member > 0 &&
            snapshot_coord_restore_wait_leader(coord, 15000, posix_snapshot_sleep_1ms) != 0) {
            snapshot_session_source_release(sess_src);
            free(sess_src);
            return "session leader failed to restore";
        }

        if (start->restore_lazy) {
            SnapshotLazy *lazy = calloc(1, sizeof(*lazy));
            PosixSnapshotLazyHost *lazy_host = calloc(1, sizeof(*lazy_host));
            if (!lazy || !lazy_host ||
                posix_snapshot_lazy_host_init(lazy_host, &worker.memory, &worker.lazy_ops) < 0) {
                if (lazy_host) posix_snapshot_lazy_host_destroy(lazy_host);
                free(lazy); free(lazy_host);
                snapshot_coord_restore_signal_fail(coord, start->restore_member);
                snapshot_session_source_release(sess_src);
                free(sess_src);
                return "cannot initialize lazy session snapshot pager";
            }
            snapshot_lazy_init(lazy, &worker.memory, &worker.lazy_source, &worker.lazy_ops, lazy_host, 0);
            if (start->restore_url && !strncmp(start->restore_url, "tcp://", 6)) {
                snapshot_lazy_set_on_drained(lazy, snapshot_postcopy_on_drained, worker.lazy_source.context);
            } else if (start->restore_url) {
                (void)snapshot_lazy_set_primary_ref(lazy, start->restore_url,
                                                    worker.lazy_http ? worker.lazy_http->etag : "");
                snapshot_prefetch_sequential_init(&worker.lazy_prefetch_state, UINT64_C(1) << 20, &worker.lazy_prefetch);
                snapshot_lazy_set_policies(lazy, &worker.lazy_prefetch, NULL);
            }
            worker.lazy = lazy;
            worker.lazy_host = lazy_host;
            restore.lazy = lazy;
        }

        SnapshotSessionMemberSpan span = sess_src->member_span[start->restore_member];
        SnapshotSubSource sub;
        SnapshotSource member_src;
        snapshot_source_sub_init(&member_src, &sub, &worker.lazy_source, span.offset, span.size);
        darwin_guest_checkpoint_restore(&restore);
        restore.session = &sess_src->session;
        restore.share_file = posix_snapshot_share_file;
        restore.required_pid = (int32_t)span.pid;
        restore.source_base = span.offset;
        error = kernel_snapshot_restore_source(&restore, &member_src);
        if (!error && !threads->count) error = -LINUX_EINVAL;
        error = posix_snapshot_restore_member_barrier(inst, &restore, start->restore_member,
                                                      start->restore_member_count, error, restore_leader_ready, (void *)start);
        snapshot_session_source_release(sess_src);
        free(sess_src);
    } else if (start->restore_url && !strncmp(start->restore_url, "tcp://", 6)) {
        SnapshotPostCopySource *pc_src = calloc(1, sizeof(*pc_src));
        if (!pc_src) return "out of memory for postcopy restore";
        char pc_err[256] = {0};
        if (posix_postcopy_connect_tcp(start->restore_url, &worker.lazy_source, pc_src, pc_err, sizeof(pc_err)) < 0) {
            snprintf(message, capacity, "%s", pc_err[0] ? pc_err : "cannot connect to postcopy server");
            free(pc_src);
            return message;
        }
        if (start->restore_lazy) {
            SnapshotLazy *lazy = calloc(1, sizeof(*lazy));
            PosixSnapshotLazyHost *lazy_host = calloc(1, sizeof(*lazy_host));
            if (!lazy || !lazy_host ||
                posix_snapshot_lazy_host_init(lazy_host, &worker.memory, &worker.lazy_ops) < 0) {
                if (lazy_host) posix_snapshot_lazy_host_destroy(lazy_host);
                free(lazy); free(lazy_host);
                snapshot_postcopy_client_destroy(pc_src);
                free(pc_src);
                return "cannot initialize lazy postcopy snapshot pager";
            }
            snapshot_lazy_init(lazy, &worker.memory, &worker.lazy_source, &worker.lazy_ops, lazy_host, 0);
            snapshot_lazy_set_on_drained(lazy, snapshot_postcopy_on_drained, pc_src);
            worker.lazy = lazy;
            worker.lazy_host = lazy_host;
            restore.lazy = lazy;
            restore.source_base = 0;
        }
        darwin_guest_checkpoint_restore(&restore);
        restore.required_pid = 0;
        error = kernel_snapshot_restore_source(&restore, &worker.lazy_source);
        if (!start->restore_lazy) {
            snapshot_postcopy_client_destroy(pc_src);
            free(pc_src);
        }
    } else if (start->restore_url) {
        SnapshotHttpSource *http_src = calloc(1, sizeof(*http_src));
        if (!http_src) return "out of memory for HTTP snapshot restore";
        int allow_http = strncmp(start->restore_url, "http://", 7) == 0;
        if (snapshot_source_http_init(&worker.lazy_source, http_src, NULL, start->restore_url, allow_http) < 0) {
            snprintf(message, capacity, "cannot open remote snapshot: %s",
                     http_src->last_error[0] ? http_src->last_error : start->restore_url);
            snapshot_source_http_destroy(http_src);
            free(http_src);
            return message;
        }
        worker.lazy_http = http_src;
        if (start->restore_lazy) {
            SnapshotLazy *lazy = calloc(1, sizeof(*lazy));
            PosixSnapshotLazyHost *lazy_host = calloc(1, sizeof(*lazy_host));
            if (!lazy || !lazy_host ||
                posix_snapshot_lazy_host_init(lazy_host, &worker.memory, &worker.lazy_ops) < 0) {
                if (lazy_host) posix_snapshot_lazy_host_destroy(lazy_host);
                free(lazy); free(lazy_host);
                return "cannot initialize lazy HTTP snapshot pager";
            }
            snapshot_lazy_init(lazy, &worker.memory, &worker.lazy_source, &worker.lazy_ops, lazy_host, 0);
            (void)snapshot_lazy_set_primary_ref(lazy, start->restore_url, http_src->etag);
            snapshot_prefetch_sequential_init(&worker.lazy_prefetch_state, UINT64_C(1) << 20, &worker.lazy_prefetch);
            snapshot_lazy_set_policies(lazy, &worker.lazy_prefetch, NULL);
            worker.lazy = lazy;
            worker.lazy_host = lazy_host;
            restore.lazy = lazy;
            restore.source_base = 0;
        }
        darwin_guest_checkpoint_restore(&restore);
        restore.required_pid = 0;
        error = kernel_snapshot_restore_source(&restore, &worker.lazy_source);
    } else {
        struct stat status;
        if (fstat(WORKER_RESTORE_FD, &status) || !S_ISREG(status.st_mode) || status.st_size <= 0)
            return "the snapshot is not a file";
        size_t size = (size_t)status.st_size;
        int lazy_fd = start->restore_lazy ? dup(WORKER_RESTORE_FD) : -1;
        if (start->restore_lazy && lazy_fd < 0) return "cannot duplicate snapshot descriptor for lazy restore";
        void *data = mmap(NULL, size, PROT_READ, MAP_PRIVATE, WORKER_RESTORE_FD, 0);
        close(WORKER_RESTORE_FD);
        if (data == MAP_FAILED) {
            if (lazy_fd >= 0) close(lazy_fd);
            return "cannot read the snapshot";
        }
        if (lazy_fd >= 0) {
            SnapshotLazy *lazy = calloc(1, sizeof(*lazy));
            PosixSnapshotLazyHost *lazy_host = calloc(1, sizeof(*lazy_host));
            PosixSnapshotFileSource *lazy_file = calloc(1, sizeof(*lazy_file));
            if (!lazy || !lazy_host || !lazy_file) {
                free(lazy); free(lazy_host); free(lazy_file);
                close(lazy_fd); munmap(data, size);
                return "out of memory for lazy snapshot restore";
            }
            if (posix_snapshot_source_file_init(&worker.lazy_source, lazy_file, lazy_fd) < 0 ||
                posix_snapshot_lazy_host_init(lazy_host, &worker.memory, &worker.lazy_ops) < 0) {
                posix_snapshot_lazy_host_destroy(lazy_host);
                free(lazy); free(lazy_host); free(lazy_file);
                close(lazy_fd); munmap(data, size);
                return "cannot initialize lazy snapshot pager";
            }
            snapshot_lazy_init(lazy, &worker.memory, &worker.lazy_source, &worker.lazy_ops, lazy_host, 0);
            worker.lazy = lazy;
            worker.lazy_host = lazy_host;
            worker.lazy_file = lazy_file;
            restore.lazy = lazy;
            restore.source_base = 0;
        }
        darwin_guest_checkpoint_restore(&restore);
        error = kernel_snapshot_restore(&restore, data, size);
        munmap(data, size);
    }
    if (!error && threads->count && !multi) error = restore_leader_ready((void *)start, &restore);
    if (error || !threads->count) {
        kernel_snapshot_device_inbox_destroy(&worker.dev_inbox);
        if (worker.lazy) {
            snapshot_lazy_destroy(worker.lazy);
            posix_snapshot_lazy_host_destroy(worker.lazy_host);
            if (worker.lazy_file) close(worker.lazy_file->fd);
            free(worker.lazy); free(worker.lazy_host); free(worker.lazy_file);
            worker.lazy = NULL; worker.lazy_host = NULL; worker.lazy_file = NULL;
            worker.memory.lazy = NULL;
        }
        if (worker.lazy_http) {
            snapshot_source_http_destroy(worker.lazy_http);
            free(worker.lazy_http);
            worker.lazy_http = NULL;
        }
        snprintf(message, capacity, "cannot restore the snapshot: %s", error ? restore.message : "it has no thread");
        return message;
    }
    int bg_fetch = (start->restore_url && !strncmp(start->restore_url, "tcp://", 6)) ? 1 : 0;
    if (worker.lazy && posix_snapshot_lazy_start(worker.lazy_host, worker.lazy, bg_fetch) < 0)
        return "cannot start lazy snapshot pager thread";
    kernel_snapshot_restore_release(&restore);
    worker.model = restore.cpu;
    x86_insn_policy_set_cpu(&worker.policy, &worker.model, &restore.isa);
    worker.space.heap_start = restore.brk_start;
    worker.space.brk = restore.brk;
    return NULL;
}

// Once the engine runs: each restored thread takes its registers, the first on this host thread
// (the bootstrap thread's place), the others on threads of their own. NULL, or why not.
static const char *restore_threads(KernelSnapshotRestoredThreads *threads, X86Thread **first) {
    for (size_t i = 0; i < threads->count; ++i) {
        X86Thread *thread = threads->threads[i].thread;
        if (x86_shadow_thread_restore(worker.shadow, &thread->state, NULL, threads->threads[i].regs,
                                      threads->threads[i].regs_size, thread->state.fs_base))
            return "the snapshot's registers do not fit this CPU";
        thread->state.gs_base = threads->threads[i].gs_base;
    }
    *first = threads->threads[0].thread;
    darwin_guest_thread_detach(&main_thread.thread);
    darwin_guest_thread_attach(&(*first)->thread, pthread_self());
    darwin_guest_thread_enter(&(*first)->thread);
    kernel_current = &(*first)->thread.task;
    for (size_t i = 1; i < threads->count; ++i) {
        X86Thread *thread = threads->threads[i].thread;
        pthread_t host;
        if (darwin_guest_create_host_thread(&host, start_thread, thread)) return "cannot start a thread of the snapshot";
        darwin_guest_thread_attach(&thread->thread, host);
        pthread_detach(host);
        ++worker.threads;
    }
    kernel_snapshot_threads_release(threads);
    return NULL;
}

// The rest of a restore's start (darwin_worker_main), before any other thread of the guest runs: the
// snapshot, the engine, and its threads, which go on where they were.
static int restore_main(const WorkerStart *start, int snapshots) {
    KernelSnapshotRestoredThreads threads = {0};
    char message[320];
    const char *failure = restore_snapshot(start, &threads, message, sizeof(message));
    if (!failure && kernel_signal_set_cpu(darwin_guest_process(), &worker.model))
        failure = "cannot configure Linux x86-64 signal frames";
    darwin_guest_show_cpu(&worker.model);
    if (!failure) failure = darwin_x86_shadow_init(&worker.memory, &worker.policy, &shadow_host, &worker.shadow);
    if (failure) return report(failure);
    // Translated code polls for safe points where several threads run (as Linux's); a lone thread
    // the gate or a signal asks for one is steered there (interrupt_guest).
    if (threads.count > 1) reset_shadow(1);
    darwin_guest_set_signal_engine(&signal_engine);
    linux_trace_set_mask(linux_trace_parse(start->trace));
    X86Thread *first;
    if ((failure = restore_threads(&threads, &first))) return report(failure);
    if (darwin_x86_shadow_thread_stacks(&first->state, &first->stacks))
        return report("cannot allocate the x86-64 thread stacks");
    if (darwin_guest_checkpoint_restored()) return report("the instance did not take the restored process");
    if (start->restore_member_count > 1 && start->restore_member > 0) {
        if (darwin_snapshot_gate_start_peer(&snapshot_engine)) return report("cannot answer the peer snapshot gate");
    } else if (snapshots && darwin_snapshot_gate_start(&snapshot_engine)) {
        return report("cannot answer the snapshot gate");
    }
    worker_start_ready(start);
    if (sigsetjmp(first->exit, 0)) pthread_exit(NULL);
    darwin_x86_shadow_run_thread(&first->state);
}

int darwin_worker_main(const WorkerStart *start) {
    int restoring = start->restore;
    if (restoring && !start->restore_url && fcntl(WORKER_RESTORE_FD, F_GETFD) < 0)
        return report("a restore needs its snapshot");
    // The first process of an instance with a name can be snapshotted: it has the gate and the
    // stream (snapshot_gate.h).
    int snapshots = fcntl(WORKER_CHECKPOINT_FD, F_GETFD) >= 0 && fcntl(WORKER_CHECKPOINT_CONTROL_FD, F_GETFD) >= 0;
    // Every process is one of an instance (host/darwin/instance.c), whose supervisor started it.
    if (fcntl(WORKER_BROKER_FD, F_GETFD) < 0 || fcntl(WORKER_LIFETIME_FD, F_GETFD) < 0)
        return report("worker requires its instance");
    // The switches are set once, here, before any other thread runs; vmia checked them already.
    if (debug_options_set(start->debug.items, start->debug.count, instance_debug_options))
        return report("--debug: a switch this worker does not have");
    if (kernel_identity_setup(start->user, start->allow_setuid ? "1" : NULL))
        return report("--user is not UID or UID:GID");
    static DarwinGuestSettings settings = {.streams = {STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO}};
    settings.egress = start->egress;
    settings.dns = start->dns;
    settings.root_url = start->root_url;
    settings.publish = start->publish.items;
    settings.publish_count = start->publish.count;
    darwin_guest_set_settings(&settings);
    // A program of an ARM architecture runs in an engine and a space of its own (darwin_cross_engine.h).
    static DarwinGuestSpace cross_space;
    const bool cross = !restoring && start->platform && !strcmp(start->platform, "linux/arm64");
    const char *failure;
    if (cross) {
        if (start->insn_policy) return report("an instruction policy is for x86-64 programs");
        failure = darwin_cross_choose_cpu(start->cpu);
        if (!failure && darwin_space_init_subpages(&cross_space)) failure = "cannot reserve the guest address space";
        if (failure) return report(failure);
        snapshots = 0;
    } else {
        // A restored process is shown the CPU its snapshot recorded (restore_snapshot).
        failure = x86_shadow_configure(start->insn_policy, restoring ? NULL : start->cpu, &worker.policy, &worker.model);
        if (failure) return report(failure);
        worker.memory.page_size = guest_abi_x86_64.page_size;
        if ((size_t)getpagesize() != worker.memory.page_size) return report("Darwin x86_64 must provide 4 KiB pages");
        if (darwin_x86_memory_init(&worker.space, &worker.memory))
            return report("cannot reserve the guest address space");
    }

    // The process's first thread, before any other runs.
    main_thread.thread = (DarwinGuestThread){.task = {.process = darwin_guest_process()}, .tid = (int32_t)getpid()};
    darwin_guest_thread_attach(&main_thread.thread, pthread_self());
    darwin_guest_thread_enter(&main_thread.thread);
    kernel_current = &main_thread.thread.task;
    worker.threads = 1;
    int restoring_wasm = 0;
    if (restoring && fcntl(WORKER_RESTORE_FD, F_GETFD) >= 0) {
        uint8_t whead[8] = {0};
        if (pread(WORKER_RESTORE_FD, whead, sizeof(whead), 0) == 8 && wasm32_is_snapshot_magic(whead, 8))
            restoring_wasm = 1;
    }
    if (cross ? darwin_guest_init(&cross_space.memory, &cross_space, WORKER_BROKER_FD, &darwin_cross_guest_engine, 0)
              : darwin_guest_init(&worker.memory, NULL, WORKER_BROKER_FD, &engine, restoring && !restoring_wasm))
        return report("cannot initialize the guest process");
    darwin_guest_set_wasm32_runner(wasm32_guest_run);
    static const DarwinWasm32SnapshotHooks wasm32_snap_hooks = {
        .is_active = wasm32_guest_is_active,
        .take = wasm32_guest_take_snapshot,
        .resume = wasm32_guest_resume_snapshot,
    };
    darwin_snapshot_gate_set_wasm32_hooks(&wasm32_snap_hooks);
    if (start->tty && !restoring) {
        int in_dup = fcntl(STDIN_FILENO, F_DUPFD_CLOEXEC, 3);
        int out_dup = fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 3);
        GuestFdTable *table = darwin_guest_process()->files->table;
        for (int fd = 0; fd < 3; ++fd) guest_fd_close(table, fd);
        if (in_dup < 0 || out_dup < 0 ||
            posix_pty_bridge_start(&main_thread.thread.task, table, in_dup, out_dup, -1, start->tty_cols,
                                   start->tty_rows))
            return report("cannot allocate the exec pseudo-terminal");
    }
    KernelProcess *process = darwin_guest_process();
    if (start->gpu != RUN_GPU_OFF) {
        char why[160] = "cannot initialize GPU";
        DarwinGles *gles = start->gpu == RUN_GPU_ON ? darwin_gles_start(why, sizeof(why)) : darwin_gles_start_lazy();
        if (!gles) {
            if (start->gpu == RUN_GPU_ON) return report(why);
        } else {
            process->instance->gpu = kernel_gpu_new(darwin_gles_gpu(gles));
            if (!process->instance->gpu && start->gpu == RUN_GPU_ON) return report("cannot initialize virtio-gpu");
        }
    }
    if (start->audio) {
        char why[160] = "cannot initialize audio";
        DarwinAudio *audio = darwin_audio_start(why, sizeof(why));
        if (!audio) return report(why);
        process->instance->audio = kernel_audio_new(darwin_audio_host(audio));
        if (!process->instance->audio) return report("cannot initialize /dev/dsp");
    }
    if (start->gui) {
        char why[160] = "cannot initialize display";
        worker.gui = darwin_gui_start(start->gui, process->instance, process->files,
                                      debug_option("wayland") != NULL, why, sizeof(why));
        if (!worker.gui) return report(why);
    }
    if (restoring) {
        if (restoring_wasm) {
            off_t sz = lseek(WORKER_RESTORE_FD, 0, SEEK_END);
            if (sz > 0 && lseek(WORKER_RESTORE_FD, 0, SEEK_SET) == 0) {
                uint8_t *buf = (uint8_t *)malloc((size_t)sz);
                if (!buf) return report("out of memory reading VMIAWASM snapshot");
                size_t rd = 0;
                while (rd < (size_t)sz) {
                    ssize_t n = read(WORKER_RESTORE_FD, buf + rd, (size_t)sz - rd);
                    if (n <= 0) break;
                    rd += (size_t)n;
                }
                if (snapshots && darwin_snapshot_gate_start(&snapshot_engine))
                    return report("cannot answer the snapshot gate");
                worker_start_ready(start);
                char werr[256] = {0};
                int rc = wasm32_guest_restore(&main_thread.thread.task, buf, rd, werr, sizeof(werr));
                free(buf);
                if (rc == 125 && werr[0]) return report(werr);
                return rc;
            }
        }
        return restore_main(start, snapshots);
    }
    if (cross) {
        if (start->cwd && darwin_guest_chdir(start->cwd)) return report("-w is not a directory of the guest");
        GuestAddress sp, pc;
        failure = darwin_cross_first_program(&cross_space, start->argv.count, (char *const *)start->argv.items,
                                             start->env.count, (char *const *)start->env.items, &sp, &pc);
        if (failure) return report(failure);
        worker_start_ready(start);
        linux_trace_set_mask(linux_trace_parse(start->trace));
        return darwin_cross_run(sp, pc) ? report("no memory to run the program") : 0;
    }
    if (kernel_signal_set_cpu(process, &worker.model)) return report("cannot configure Linux x86-64 signal frames");
    darwin_guest_show_cpu(&worker.model);

    if (start->cwd && darwin_guest_chdir(start->cwd)) return report("-w is not a directory of the guest");
    if (start->argv.count > 0) {
        KernelExec wexec = {0};
        if (kernel_exec_search(process->files, start->argv.items[0],
                               start->argv.count, (char *const *)start->argv.items,
                               start->env.count, (char *const *)start->env.items, &wexec) == 0) {
            if (wasm32_is_magic(wexec.contents.data, wexec.contents.size)) {
                if (snapshots && darwin_snapshot_gate_start(&snapshot_engine))
                    return report("cannot answer the snapshot gate");
                worker_start_ready(start);
                char werr[256] = {0};
                int rc = wasm32_guest_run(&main_thread.thread.task, wexec.contents.data, wexec.contents.size,
                                          wexec.program[0] ? wexec.program : start->argv.items[0],
                                          wexec.argc, wexec.argv, wexec.envc, wexec.envp,
                                          snapshots, NULL, 0, werr, sizeof(werr));
                kernel_exec_release(&wexec);
                if (rc == 125 && werr[0]) return report(werr);
                return rc;
            }
            kernel_exec_release(&wexec);
        }
    }
    KernelProgram program;
    int error = darwin_guest_first_program(start->argv.count, (char *const *)start->argv.items, start->env.count,
                                           (char *const *)start->env.items, &program);
    if (error) {
        fprintf(stderr, "vmia: cannot run %s (Linux errno %d)\n", start->argv.items[0], -error);
        return 126;
    }
    GuestAddress entry, stack;
    failure = darwin_x86_program_load(&worker.space, process->instance, &program, &worker.model, &entry, &stack);
    if (!failure) darwin_guest_show_program(&program);
    kernel_program_release(&program);
    if (failure) return report(failure);
    worker_start_ready(start);
    linux_trace_set_mask(linux_trace_parse(start->trace));
    if ((failure = darwin_x86_shadow_init(&worker.memory, &worker.policy, &shadow_host, &worker.shadow)))
        return report(failure);
    darwin_guest_set_signal_engine(&signal_engine);
    darwin_x86_shadow_start(&main_thread.state, entry.value, stack.value);
    if (darwin_x86_shadow_thread_stacks(&main_thread.state, &main_thread.stacks))
        return report("cannot allocate the x86-64 thread stacks");
    if (snapshots && darwin_snapshot_gate_start(&snapshot_engine)) return report("cannot answer the snapshot gate");
    // The first thread ends before the others: its host thread ends here, and the process with
    // the last.
    if (sigsetjmp(main_thread.exit, 0)) pthread_exit(NULL);
    darwin_x86_shadow_run_thread(&main_thread.state);
}

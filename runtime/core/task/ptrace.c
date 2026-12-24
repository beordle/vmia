// ptrace (core/task/ptrace.h, refactor/32-ptrace.md).

#include "core/task/ptrace.h"

#include "abi/guest_abi.h"
#include "core/linux_errno.h"
#include "core/syscall_compat.h"
#include "core/instance/process_table.h"
#include "core/task/observe.h"
#include "core/task/remote.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_process.h"
#include "core/task/sys_signal.h"
#include "core/task/sys_task.h"
#include "core/task/task.h"

#include <stdatomic.h>
#include <stddef.h>
#include <string.h>

enum {
    LINUX_PTRACE_TRACEME = 0, LINUX_PTRACE_PEEKTEXT = 1, LINUX_PTRACE_PEEKDATA = 2, LINUX_PTRACE_PEEKUSER = 3,
    LINUX_PTRACE_POKETEXT = 4, LINUX_PTRACE_POKEDATA = 5, LINUX_PTRACE_POKEUSER = 6, LINUX_PTRACE_CONT = 7,
    LINUX_PTRACE_KILL = 8, LINUX_PTRACE_SINGLESTEP = 9, LINUX_PTRACE_GETREGS = 12, LINUX_PTRACE_SETREGS = 13,
    LINUX_PTRACE_GETFPREGS = 14, LINUX_PTRACE_SETFPREGS = 15, LINUX_PTRACE_ATTACH = 16,
    LINUX_PTRACE_DETACH = 17, LINUX_PTRACE_SETOPTIONS = 0x4200, LINUX_PTRACE_GETEVENTMSG = 0x4201,
    LINUX_PTRACE_GETSIGINFO = 0x4202, LINUX_PTRACE_SETSIGINFO = 0x4203, LINUX_PTRACE_GETREGSET = 0x4204,
    LINUX_PTRACE_SETREGSET = 0x4205, LINUX_PTRACE_SEIZE = 0x4206, LINUX_PTRACE_GETSIGMASK = 0x420a,
    LINUX_PTRACE_SETSIGMASK = 0x420b, LINUX_PTRACE_SYSCALL = 24, LINUX_PTRACE_GET_SYSCALL_INFO = 0x420e,
    LINUX_PTRACE_INTERRUPT = 0x4207, LINUX_PTRACE_LISTEN = 0x4208,
    LINUX_NT_PRSTATUS = 1, LINUX_NT_PRFPREG = 2, LINUX_NT_X86_XSTATE = 0x202,
    O_TRACESYSGOOD = 1, O_TRACEEXEC = 1 << KERNEL_PTRACE_EVENT_EXEC, O_TRACEVFORKDONE = 1 << KERNEL_PTRACE_EVENT_VFORK_DONE,
    O_TRACEEXIT = 1 << KERNEL_PTRACE_EVENT_EXIT, O_TRACESECCOMP = 1 << KERNEL_PTRACE_EVENT_SECCOMP,
    // PTRACE_GET_SYSCALL_INFO's op, and the message of a system call stop (PTRACE_EVENTMSG_SYSCALL_*).
    INFO_NONE = 0, INFO_ENTRY = 1, INFO_EXIT = 2, INFO_SECCOMP = 3,
    LINUX_CLONE_UNTRACED = 0x00800000,
    // PTRACE_O_TRACESYSGOOD through PTRACE_O_TRACESECCOMP, PTRACE_O_EXITKILL, PTRACE_O_SUSPEND_SECCOMP.
    SUPPORTED_OPTIONS = 0xff | (1 << 20) | (1 << 21),
    LINUX_SIGTRAP = 5, LINUX_SIGKILL = 9, LINUX_SIGCHLD = 17, LINUX_SIGSTOP = 19, MAX_SIGNAL = 64,
};

// What a tracer asks of its stopped tracee, which the tracee does itself (KernelRemoteRequest.op,
// KERNEL_REMOTE_THREAD); its memory is its process relay's (core/task/remote.h).
enum {
    ASK_GET_REGS = KERNEL_REMOTE_THREAD_OPS, // register set `address` (NT_PRSTATUS, NT_PRFPREG, NT_X86_XSTATE) out
    ASK_SET_REGS, // register set `address` from the input
    ASK_GET_MASK, // its blocked signals
    ASK_SET_MASK,
    ASK_SYSCALL_INFO, // PTRACE_GET_SYSCALL_INFO's struct out
    ASK_GET_DEBUGREG, // u_debugreg[address] out
    ASK_SET_DEBUGREG, // u_debugreg[address] from input
};

// Linux's struct ptrace_syscall_info, and how much of it each op fills.
typedef struct {
    uint8_t op;
    uint8_t pad[3];
    uint32_t arch;
    uint64_t instruction_pointer, stack_pointer;
    union {
        struct { uint64_t nr, args[6]; } entry;
        struct { int64_t rval; uint8_t is_error; } exit;
        struct { uint64_t nr, args[6]; uint32_t ret_data; } seccomp;
    };
} LinuxSyscallInfo;
enum { INFO_NONE_BYTES = 24, INFO_ENTRY_BYTES = 24 + 7 * 8, INFO_EXIT_BYTES = 24 + 8 + 1, INFO_SECCOMP_BYTES = 24 + 7 * 8 + 4 };
_Static_assert(offsetof(LinuxSyscallInfo, entry) == INFO_NONE_BYTES, "struct ptrace_syscall_info");
// The largest register set of a guest ABI (x86-64 NT_X86_XSTATE, up to GUEST_CONTEXT_RECORD_MAX).
enum { REGS_CAPACITY = GUEST_CONTEXT_RECORD_MAX };

KernelPtraceCredentials kernel_ptrace_credentials(const KernelCredentials *cred) {
    return (KernelPtraceCredentials){
        .uid = cred->uid, .euid = cred->euid, .suid = cred->suid, .fsuid = cred->fsuid,
        .gid = cred->gid, .egid = cred->egid, .sgid = cred->sgid, .fsgid = cred->fsgid,
        .user_namespace = cred->user_namespace, .permitted = cred->cap_permitted, .effective = cred->cap_effective,
    };
}

int kernel_ptrace_may_attach(const KernelCredentials *tracer, const KernelPtraceCredentials *target, int dumpable,
                             int creds) {
    if (tracer->user_namespace != target->user_namespace) return -LINUX_EPERM;
    if (kernel_cred_effective_cap(tracer, KERNEL_CAP_SYS_PTRACE)) return 0;
    // As __ptrace_may_access: the caller's uid and gid of the mode against all three of the target's.
    uint32_t uid = creds == KERNEL_PTRACE_FSCREDS ? tracer->fsuid : tracer->uid;
    uint32_t gid = creds == KERNEL_PTRACE_FSCREDS ? tracer->fsgid : tracer->gid;
    if (!dumpable || uid != target->uid || uid != target->euid || uid != target->suid ||
        gid != target->gid || gid != target->egid || gid != target->sgid ||
        (target->permitted & ~tracer->cap_permitted)) return -LINUX_EPERM;
    return 0;
}

// ---- The tracee ---------------------------------------------------------------------------------

static KernelPtraceRecord *trace_of(const KernelTask *task, KernelProcessTable **table) {
    *table = task->process ? kernel_process_table(task->process) : NULL;
    if (!*table || !task->work || task->work == &task->own_work) return NULL;
    return kernel_ptable_trace_of(*table, task->work);
}

int kernel_ptrace_traced(const KernelTask *task) {
    KernelProcessTable *table;
    const KernelPtraceRecord *trace = trace_of(task, &table);
    return trace && __atomic_load_n(&trace->tracer, __ATOMIC_ACQUIRE) != 0;
}

// ---- The stopped tracee: what its tracer asks -----------------------------------------------------

// The stop of a thread, which answers its tracer's requests: its registers where the guest goes on,
// and the system call it is in (-1: none), which orig_rax shows.
typedef struct {
    KernelTask *task;
    GuestContext *regs;
    int64_t syscall;
} Stop;

// The worker's FS and GS bases of the thread (HostTask.thread_bases): read with `set` 0, else set.
// A worker without them has none: they read as 0, and setting them fails.
static int thread_bases(KernelTask *task, int set, uint64_t bases[2]) {
    const Host *host = task->process->host;
    if (!host || !host->task || !host->task->thread_bases) return set ? -LINUX_EIO : 0;
    host->task->thread_bases(task, set, bases);
    return 0;
}

static const GuestSignalLayout *process_signal_layout(KernelProcess *process) {
    if (!process->signal_layout.machine)
        guest_signal_layout(&(GuestCpuModel){.machine = (uint16_t)process->machine}, &process->signal_layout);
    return &process->signal_layout;
}

// A register request's `address`: the set, and in the high half the machine of the ABI whose view
// of the registers is asked for (0: the tracee's own, as PTRACE_GETREGSET has them; the tracer's
// for GETREGS and PEEKUSER, as Linux's task_user_regset_view of the tracer).
static uint64_t regs_address(uint64_t set, uint32_t view) { return set | (uint64_t)view << 32; }

static const GuestAbi *view_of(const GuestAbi *own, uint64_t address) {
    uint32_t machine = (uint32_t)(address >> 32);
    if (!machine || own->machine == machine) return own;
    return own->ptrace_other && own->ptrace_other->machine == machine ? own->ptrace_other : NULL;
}

static int get_regs(Stop *stop, uint64_t address, unsigned char *out, uint64_t *size) {
    const GuestAbi *abi = view_of(stop->task->process->abi, address);
    uint64_t set = (uint32_t)address;
    if (!abi) return -LINUX_EIO;
    if (set == LINUX_NT_PRSTATUS) {
        uint64_t bases[2] = {0, 0};
        thread_bases(stop->task, 0, bases);
        abi->ptrace_regs_get(stop->regs, bases, stop->syscall, out);
        *size = abi->ptrace_regs_bytes;
        return 0;
    }
    if (set == LINUX_NT_PRFPREG) {
        abi->ptrace_fpregs_get(stop->regs, out);
        *size = abi->ptrace_fpregs_bytes;
        return 0;
    }
    if (set == LINUX_NT_X86_XSTATE) {
        if (!abi->ptrace_xstate_get) return -LINUX_EINVAL;
        size_t bytes = abi->ptrace_xstate_get(stop->regs, process_signal_layout(stop->task->process), out,
                                              REGS_CAPACITY);
        if (!bytes) return -LINUX_ENODEV;
        *size = bytes;
        return 0;
    }
    return -LINUX_EINVAL;
}

static int set_regs(Stop *stop, uint64_t address, const unsigned char *in, size_t size) {
    const GuestAbi *abi = view_of(stop->task->process->abi, address);
    uint64_t set = (uint32_t)address;
    if (!abi) return -LINUX_EIO;
    if (set == LINUX_NT_PRFPREG) return abi->ptrace_fpregs_set(stop->regs, in);
    if (set == LINUX_NT_X86_XSTATE) {
        if (!abi->ptrace_xstate_set) return -LINUX_EINVAL;
        return abi->ptrace_xstate_set(stop->regs, process_signal_layout(stop->task->process), in, size);
    }
    if (set != LINUX_NT_PRSTATUS) return -LINUX_EINVAL;
    uint64_t bases[2] = {0, 0};
    thread_bases(stop->task, 0, bases);
    uint64_t was[2] = {bases[0], bases[1]};
    int error = abi->ptrace_regs_set(stop->regs, bases, &stop->syscall, in);
    if (!error && (bases[0] != was[0] || bases[1] != was[1])) error = thread_bases(stop->task, 1, bases);
    return error;
}

// Does what is asked, under the SIGNAL class's locks, which the thread holds again as its sleep
// returns (KernelProcessTableHost.wait): the result, with the bytes that go back in `data` and
// their number in *size.
static int64_t answer(Stop *stop, const KernelRemoteRequest *request, unsigned char *data, size_t *size) {
    KernelTask *task = stop->task;
    uint64_t mask;
    *size = 0;
    switch (request->op) {
    case ASK_GET_REGS: {
        uint64_t bytes = 0;
        int error = get_regs(stop, request->address, data, &bytes);
        *size = (size_t)bytes;
        return error;
    }
    case ASK_SET_REGS: return set_regs(stop, request->address, data, (size_t)request->size);
    case ASK_GET_DEBUGREG: {
        const GuestAbi *abi = task->process->abi;
        uint64_t index = request->address;
        if (!abi->ptrace_debugreg_get || index >= 8) return -LINUX_EIO;
        uint64_t val = abi->ptrace_debugreg_get(task->trace_stop.debugreg, (unsigned)index);
        memcpy(data, &val, sizeof(val));
        *size = sizeof(val);
        return 0;
    }
    case ASK_SET_DEBUGREG: {
        const GuestAbi *abi = task->process->abi;
        if (!abi->ptrace_debugreg_set || request->address >= 8) return -LINUX_EIO;
        uint64_t val;
        memcpy(&val, data, sizeof(val));
        return abi->ptrace_debugreg_set(task->trace_stop.debugreg, task->trace_stop.debugreg_slot,
                                        (unsigned)request->address, val);
    }
    case ASK_GET_MASK:
        mask = atomic_load_explicit(&task->signal_mask, memory_order_relaxed);
        memcpy(data, &mask, sizeof(mask));
        *size = sizeof(mask);
        return 0;
    case ASK_SYSCALL_INFO: {
        // As Linux's ptrace_get_syscall_info: the op from the stop's siginfo, which a system call
        // stop has only with PTRACE_O_TRACESYSGOOD.
        const GuestAbi *abi = task->process->abi;
        KernelProcessTable *table;
        const KernelPtraceRecord *trace = trace_of(task, &table);
        int sysgood = trace && trace->siginfo.ssi_code == (LINUX_SIGTRAP | 0x80);
        int seccomp = trace && trace->siginfo.ssi_code == (LINUX_SIGTRAP | (KERNEL_PTRACE_EVENT_SECCOMP << 8));
        int point = task->trace_stop.point;
        LinuxSyscallInfo info = {.op = INFO_NONE, .arch = abi->audit_arch,
                                 .instruction_pointer = abi->program_counter(stop->regs),
                                 .stack_pointer = abi->stack_pointer(stop->regs)};
        *size = INFO_NONE_BYTES;
        if (sysgood && point == KERNEL_TRACE_ENTRY) {
            info.op = INFO_ENTRY;
            info.entry.nr = (uint64_t)stop->syscall;
            memcpy(info.entry.args, task->trace_stop.args, sizeof(info.entry.args));
            *size = INFO_ENTRY_BYTES;
        } else if (sysgood && point == KERNEL_TRACE_EXIT) {
            info.op = INFO_EXIT;
            info.exit.rval = abi->syscall_value(stop->regs);
            info.exit.is_error = info.exit.rval < 0 && info.exit.rval >= -4095; // IS_ERR_VALUE
            *size = INFO_EXIT_BYTES;
        } else if (seccomp && point == KERNEL_TRACE_SECCOMP) {
            info.op = INFO_SECCOMP;
            info.seccomp.nr = (uint64_t)stop->syscall;
            memcpy(info.seccomp.args, task->trace_stop.args, sizeof(info.seccomp.args));
            info.seccomp.ret_data = (uint32_t)trace->message;
            *size = INFO_SECCOMP_BYTES;
        }
        memcpy(data, &info, sizeof(info));
        return 0;
    }
    case ASK_SET_MASK:
        memcpy(&mask, data, sizeof(mask));
        // As Linux: SIGKILL and SIGSTOP cannot be blocked.
        mask &= ~((UINT64_C(1) << (LINUX_SIGKILL - 1)) | (UINT64_C(1) << (LINUX_SIGSTOP - 1)));
        kernel_signal_swap_mask(task, mask);
        return 0;
    }
    return -LINUX_EIO;
}

// The stop's sleep on the tracee's `wake` (KernelParkWordWait): the process table host's, which
// lets go of the locks kernel_current holds. It has no deadline.
static int wait_wake(void *context, KernelTask *task, _Atomic uint32_t *word, uint32_t seen, int64_t deadline_ns) {
    (void)task, (void)deadline_ns;
    KernelProcessTable *table = context;
    return table->host->wait(table->context, NULL, word, seen);
}

// The stop asked once (refactor/35-exec-phases.md, section 4): answers the tracer's requests
// queued so far; 0 once the tracer has restarted the thread or let it go (it is no longer
// stopped), else 1 with in *wait what to wait for before it asks again. A change of either is
// made under the table's lock, then `wake` changes, so the look after `seen` is read sees it.
// A SIGKILL ends the process meanwhile: where its default action is the host's, at once; where
// the process ends alone in its host process (refactor/22-single-process.md, section 15), its
// threads are told to end (KernelTask.exiting) and woken (kernel_ptrace_end), and the thread
// leaves the stop to end, as Linux's ptrace_stop is left for a fatal signal.
static int hold_stopped(Stop *stop, KernelProcessTable *table, KernelPtraceRecord *trace, KernelHoldWait *wait) {
    for (;;) {
        uint32_t seen = atomic_load_explicit(&trace->wake, memory_order_acquire);
        if (!__atomic_load_n(&trace->stopped, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&stop->task->exiting, __ATOMIC_ACQUIRE))
            return 0;
        KernelRemoteRequest request;
        uint32_t slot;
        unsigned char data[REGS_CAPACITY];
        if (kernel_ptable_remote_take(table, KERNEL_REMOTE_THREAD, 0, stop->task->tid, &request, &slot, data,
                                      sizeof(data))) {
            size_t size;
            int64_t result = answer(stop, &request, data, &size);
            kernel_ptable_remote_answer(table, slot, &request, result, data, size);
            continue;
        }
        if (!table->host || !table->host->wait) return 0;
        *wait = (KernelHoldWait){.wait = wait_wake, .context = table, .word = &trace->wake, .seen = seen,
                                 .deadline_ns = -1};
        return 1;
    }
}

void kernel_ptrace_end(KernelTask *task) {
    KernelProcessTable *table;
    if (trace_of(task, &table)) kernel_ptable_ptrace_wake(table, task->tid);
}

int kernel_ptrace_stop_signal(KernelTask *task, int64_t syscall, const LinuxSignalfdSiginfo *info) {
    int signal = (int)info->ssi_signo;
    KernelProcessTable *table;
    KernelPtraceRecord *trace = trace_of(task, &table);
    if (!trace || signal == LINUX_SIGKILL || !__atomic_load_n(&trace->tracer, __ATOMIC_ACQUIRE)) return 0;
    uint32_t seen; // hold_stopped reads `wake` again before each look
    if (!kernel_ptable_ptrace_stop(table, task->tid, (signal << 8) | 0x7f, info, 0, &seen)) return 0;
    task->trace_stop.stopped = 1;
    task->trace_stop.point = KERNEL_TRACE_SIGNAL;
    task->trace_stop.where = KERNEL_TRACE_OUTSIDE;
    task->trace_stop.syscall = syscall;
    return 1;
}

int kernel_ptrace_hold(KernelTask *task, struct GuestContext *regs, KernelHoldWait *wait) {
    if (!task->trace_stop.stopped) return 0;
    // Clear synthetic TF forced by PTRACE_SINGLESTEP before the tracer inspects registers.
    if (task->trace_stop.forced_tf) {
        if (task->process->abi && task->process->abi->ptrace_single_step)
            task->process->abi->ptrace_single_step(regs, 0);
        task->trace_stop.forced_tf = 0;
    }
    KernelProcessTable *table;
    KernelPtraceRecord *trace = trace_of(task, &table);
    if (!trace) return 0;
    Stop stop = {.task = task, .regs = regs, .syscall = task->trace_stop.syscall};
    int held = hold_stopped(&stop, table, trace, wait);
    task->trace_stop.syscall = stop.syscall; // as SETREGS left it
    return held;
}

int kernel_ptrace_resume(KernelTask *task, LinuxSignalfdSiginfo *info) {
    if (!task->trace_stop.stopped) return (int)info->ssi_signo;
    task->trace_stop.stopped = 0;
    KernelProcessTable *table;
    KernelPtraceRecord *trace = trace_of(task, &table);
    if (!trace) return 0;
    task->trace_stop.step_pending = __atomic_load_n(&trace->step, __ATOMIC_ACQUIRE) != 0;
    int resume = __atomic_load_n(&trace->resume, __ATOMIC_ACQUIRE);
    if (resume <= 0 || resume > MAX_SIGNAL) return 0;
    // An event's restart passes nothing on; a system call stop's sends the signal (Linux's
    // ptrace_report_syscall, send_sig with priv: SI_KERNEL).
    int point = task->trace_stop.point;
    if (point == KERNEL_TRACE_EVENT || point == KERNEL_TRACE_SECCOMP || point == KERNEL_TRACE_GROUP) return 0;
    if (task->trace_stop.point != KERNEL_TRACE_SIGNAL) {
        *info = (LinuxSignalfdSiginfo){.ssi_signo = (uint32_t)resume, .ssi_code = LINUX_SI_KERNEL};
        return resume;
    }
    // As Linux's ptrace_signal: the signal the restart passes on; another than the one that stopped
    // it comes from the tracer, unless the tracer gave its siginfo (PTRACE_SETSIGINFO).
    LinuxSignalfdSiginfo left = trace->siginfo;
    if ((int)left.ssi_signo == resume) {
        *info = left;
    } else {
        int32_t tracer = __atomic_load_n(&trace->tracer_tgid, __ATOMIC_ACQUIRE);
        *info = (LinuxSignalfdSiginfo){.ssi_signo = (uint32_t)resume, .ssi_code = LINUX_SI_USER,
                                       .ssi_pid = (uint32_t)(tracer > 0 ? tracer : 0)};
    }
    return resume;
}

void kernel_ptrace_apply_step(KernelTask *task, struct GuestContext *regs) {
    if (!task->trace_stop.step_pending) return;
    task->trace_stop.step_pending = 0;
    const GuestAbi *abi = task->process ? task->process->abi : NULL;
    if (!abi || !abi->ptrace_single_step) return;
    if (!abi->ptrace_single_step(regs, 1)) task->trace_stop.forced_tf = 1;
}

// ---- System call stops and events ---------------------------------------------------------------

// The exit and exit_group of the call's architecture (IA-32's int $0x80 in an x86-64 process too),
// before which PTRACE_EVENT_EXIT stops.
static int ends_thread(GuestMachine machine, uint64_t number) {
    if (machine == GUEST_AARCH64) return number == 93 || number == 94;
    if (machine == GUEST_I386) return number == 1 || number == 252;
    if (machine == GUEST_AARCH32) return number == 1 || number == 248;
    return number == 60 || number == 231;
}

// A stop with wait status `code` << 8 | 0x7f, and siginfo `signo` with `code` (none for 0): its
// tracer finds it, and the thread holds once it is back in the host (kernel_signal_hold). 1 when it
// is stopped, 0 when nobody traces it any more.
static int stop_as(KernelTask *task, KernelProcessTable *table, int32_t code, int signo, uint64_t message, int point,
                   int where, int64_t syscall) {
    const LinuxSignalfdSiginfo info = {.ssi_signo = (uint32_t)signo, .ssi_code = signo ? code : 0};
    uint32_t seen;
    if (!kernel_ptable_ptrace_stop(table, task->tid, (code << 8) | 0x7f, &info, message, &seen)) return 0;
    KernelTraceStop *stop = &task->trace_stop;
    stop->stopped = 1;
    stop->point = point;
    stop->where = where;
    stop->syscall = syscall;
    return 1;
}

// The stop of a system call or an event, with siginfo code `code` (SIGTRAP or the stop signal, and
// what Linux adds to it).
static int stop_with(KernelTask *task, KernelProcessTable *table, int32_t code, uint64_t message, int point,
                     int where, int64_t syscall) {
    return stop_as(task, table, code, code & 0x7f, message, point, where, syscall);
}

// A system call stop's siginfo code: SIGTRAP, with 0x80 for PTRACE_O_TRACESYSGOOD.
static int32_t syscall_code(const KernelPtraceRecord *trace) {
    return LINUX_SIGTRAP | ((__atomic_load_n(&trace->options, __ATOMIC_RELAXED) & O_TRACESYSGOOD) ? 0x80 : 0);
}

// The signal a thread sends itself instead of an event (KERNEL_PTRACE_SIGNAL), from the kernel, as
// Linux's sigaddset (a new tracee's SIGSTOP) and send_sig (an execve's SIGTRAP) give it: SI_USER, no
// sender. Under the SIGNAL class's locks.
static void post_self(KernelTask *task, int32_t event) {
    if (!(event & 0xff)) return; // only the event's call goes on
    const LinuxSignalfdSiginfo info = {.ssi_signo = (uint32_t)(event & 0xff), .ssi_code = LINUX_SI_USER};
    kernel_signal_queue_post(&task->pending, &info);
    kernel_observe_exit(task, KERNEL_EXIT_SIGNAL);
}

// What the thread is still to stop with (KernelPtraceRecord.event), taken: 0 for nothing, and in
// *call the system call it came in (-1: none). Read once without the table's lock first, as each
// traced call does.
static int32_t take_event(KernelTask *task, KernelProcessTable *table, KernelPtraceRecord *trace, uint64_t *message,
                          int32_t *call) {
    *message = 0;
    *call = -1;
    atomic_store_explicit(&task->trapped, 0u, memory_order_relaxed); // here it looks
    if (!__atomic_load_n(&trace->event, __ATOMIC_ACQUIRE) && !__atomic_load_n(&trace->trap, __ATOMIC_ACQUIRE))
        return 0;
    return kernel_ptable_ptrace_take_event(table, task->tid, message, call);
}

int kernel_ptrace_syscall_enter(KernelTask *task, uint64_t number, const uint64_t args[6]) {
    KernelTraceStop *stop = &task->trace_stop;
    KernelProcessTable *table;
    KernelPtraceRecord *trace = trace_of(task, &table);
    if (!trace || !__atomic_load_n(&trace->tracer, __ATOMIC_ACQUIRE) || !kernel_signal_delivers(task->process) ||
        task->trace_stop.stopped) {
        stop->in_call = 0;
        return 0;
    }
    // Its way out looks, whatever it does: its tracer's stops, or the call it is in to forget.
    kernel_observe_exit(task, KERNEL_EXIT_STATE);
    uint64_t message;
    int32_t carried; // a call an event carries ends here unseen: the host looks before a program runs
    int32_t event = take_event(task, table, trace, &message, &carried);
    if (!event && !stop->in_call) {
        // Its entry: the call is the tracer's to see from here to its exit stop.
        stop->in_call = 1;
        stop->exit_reported = 0;
        stop->filters = KERNEL_PTRACE_FILTERS_LOOK;
        stop->call = number;
        memcpy(stop->args, args, sizeof(stop->args));
        if (__atomic_load_n(&trace->syscalls, __ATOMIC_ACQUIRE)) {
            stop->before = 1;
            stop->before_event = 0;
            return 1;
        }
    }
    if (!event) return 0;
    stop->before = 1;
    stop->before_event = event;
    stop->before_message = message;
    return 1;
}

int kernel_ptrace_syscall_run(KernelTask *task, GuestMachine machine, uint64_t number, const uint64_t args[6]) {
    KernelTraceStop *stop = &task->trace_stop;
    if (!stop->in_call || stop->exit_reported || !ends_thread(machine, number)) return 0;
    KernelProcessTable *table;
    const KernelPtraceRecord *trace = trace_of(task, &table);
    if (!trace || !__atomic_load_n(&trace->tracer, __ATOMIC_ACQUIRE) ||
        !(__atomic_load_n(&trace->options, __ATOMIC_RELAXED) & O_TRACEEXIT))
        return 0;
    // As Linux's do_exit: PTRACE_EVENT_EXIT with the status it ends with, before anything ends.
    stop->exit_reported = 1;
    stop->filters = KERNEL_PTRACE_FILTERS_PASSED;
    stop->before = 1;
    stop->before_event = KERNEL_PTRACE_EVENT_EXIT;
    stop->before_message = (args[0] & 0xff) << 8;
    return 1;
}

int kernel_ptrace_before_call(KernelTask *task, GuestContext *regs, uint64_t number) {
    KernelTraceStop *stop = &task->trace_stop;
    const GuestAbi *abi = task->process->abi;
    int32_t event = stop->before_event;
    stop->before = 0;
    stop->before_event = 0;
    KernelProcessTable *table;
    KernelPtraceRecord *trace = trace_of(task, &table);
    if (trace && !(event & KERNEL_PTRACE_SIGNAL) && !task->exiting) {
        abi->syscall_entry_view(regs);
        int32_t code = event ? LINUX_SIGTRAP | (event << 8) : syscall_code(trace);
        uint64_t message = event ? stop->before_message : INFO_ENTRY;
        int point = !event ? KERNEL_TRACE_ENTRY
                    : event == KERNEL_PTRACE_EVENT_SECCOMP ? KERNEL_TRACE_SECCOMP : KERNEL_TRACE_EVENT;
        if (stop_with(task, table, code, message, point, KERNEL_TRACE_BEFORE, (int64_t)number)) return 1;
    }
    if (event & KERNEL_PTRACE_SIGNAL) post_self(task, event);
    abi->syscall_rerun(regs, number);
    return 0;
}

// The end of the system call the thread is in, from its event `event` (taken: its message and
// the call it came in, `carried`) on: each event's stop, then the call's exit stop. An event's call
// is the thread's from here: an execve's, whose new program may have started in another worker.
static int after(KernelTask *task, KernelProcessTable *table, KernelPtraceRecord *trace, int32_t event,
                 uint64_t message, int32_t carried) {
    KernelTraceStop *stop = &task->trace_stop;
    for (;; event = take_event(task, table, trace, &message, &carried)) {
        if (carried >= 0) {
            stop->in_call = 1;
            stop->exit_reported = 0;
            stop->call = (uint64_t)carried;
        }
        int64_t call = stop->in_call ? (int64_t)stop->call : -1;
        if (event & KERNEL_PTRACE_SIGNAL) {
            post_self(task, event);
            continue;
        }
        if (event && stop_with(task, table, LINUX_SIGTRAP | (event << 8), message, KERNEL_TRACE_EVENT,
                               KERNEL_TRACE_AFTER, call))
            return 1;
        break;
    }
    int64_t call = stop->in_call ? (int64_t)stop->call : -1;
    int exit_stop = stop->in_call && __atomic_load_n(&trace->syscalls, __ATOMIC_ACQUIRE);
    stop->in_call = 0;
    return exit_stop && stop_with(task, table, syscall_code(trace), INFO_EXIT, KERNEL_TRACE_EXIT, KERNEL_TRACE_AFTER,
                                  call);
}

int kernel_ptrace_after_call(KernelTask *task, GuestContext *regs) {
    (void)regs;
    KernelTraceStop *stop = &task->trace_stop;
    KernelProcessTable *table;
    KernelPtraceRecord *trace = trace_of(task, &table);
    int64_t call = stop->in_call ? (int64_t)stop->call : -1;
    if (!trace || !__atomic_load_n(&trace->tracer, __ATOMIC_ACQUIRE) || task->exiting) {
        stop->in_call = 0;
        return 0;
    }
    // A stop made for it while it ran something else (its vfork child), which it takes up now.
    if (__atomic_load_n(&trace->stopped, __ATOMIC_ACQUIRE)) {
        stop->stopped = 1;
        stop->point = KERNEL_TRACE_EVENT;
        stop->where = KERNEL_TRACE_AFTER;
        stop->syscall = call;
        return 1;
    }
    uint64_t message;
    int32_t carried;
    int32_t event = take_event(task, table, trace, &message, &carried);
    if (after(task, table, trace, event, message, carried)) return 1;
    // Single-stepping across a system call stops with SIGTRAP right after it returns, before the next
    // instruction runs: Linux's syscall_exit_work reports the step itself (x86's
    // user_single_step_report), with TRAP_BRKPT, not the TRAP_TRACE of a #DB.
    if (stop->forced_tf) {
        const GuestAbi *abi = task->process->abi;
        if (abi && abi->ptrace_single_step) abi->ptrace_single_step(regs, 0);
        stop->forced_tf = 0;
        const LinuxSignalfdSiginfo trap_info = {
            .ssi_signo = LINUX_SIGTRAP, .ssi_code = 1, // TRAP_BRKPT
            .ssi_addr = abi ? abi->program_counter(regs) : 0,
        };
        if (kernel_ptrace_stop_signal(task, (int64_t)call, &trap_info)) {
            stop->forced = 1;
            return 1;
        }
    }
    return 0;
}

int kernel_ptrace_outside(KernelTask *task, GuestContext *regs) {
    (void)regs;
    KernelProcessTable *table;
    KernelPtraceRecord *trace = trace_of(task, &table);
    if (!trace) return 0;
    uint64_t message;
    int32_t carried;
    int32_t event = take_event(task, table, trace, &message, &carried);
    if (event) {
        task->trace_stop.number = (uint64_t)-1;
        task->trace_stop.interrupted = 0;
        task->trace_stop.restart = GUEST_RESTART_NEVER;
    }
    // A new program, in the execve that started it in this worker: it returns from the call now.
    if (carried >= 0) return after(task, table, trace, event, message, carried);
    if (event & KERNEL_PTRACE_SIGNAL) post_self(task, event);
    if (!event || (event & KERNEL_PTRACE_SIGNAL)) return 0;
    return stop_with(task, table, LINUX_SIGTRAP | (event << 8), message, KERNEL_TRACE_EVENT, KERNEL_TRACE_OUTSIDE, -1);
}

int kernel_ptrace_go_on(KernelTask *task, GuestContext *regs) {
    KernelTraceStop *stop = &task->trace_stop;
    if (stop->where == KERNEL_TRACE_BEFORE) {
        // An entry's or a seccomp stop's call the tracer may skip (orig_rax -1); an event's runs.
        int skippable = stop->point == KERNEL_TRACE_ENTRY || stop->point == KERNEL_TRACE_SECCOMP;
        if (!skippable || stop->syscall != -1) {
            task->process->abi->syscall_rerun(regs, (uint64_t)stop->syscall); // the call as the tracer left it
            stop->call = (uint64_t)stop->syscall;
            if (stop->point == KERNEL_TRACE_SECCOMP) stop->filters = KERNEL_PTRACE_FILTERS_AGAIN;
            return KERNEL_TRACE_RERUN;
        }
        // Skipped (orig_rax -1): it returns what the tracer left in its result register, through
        // its exit stop.
        stop->number = (uint64_t)-1;
        stop->interrupted = 0;
        stop->restart = GUEST_RESTART_NEVER;
        stop->call = (uint64_t)-1;
        return kernel_ptrace_after_call(task, regs) ? KERNEL_TRACE_HELD : KERNEL_TRACE_DELIVER;
    }
    if (stop->where == KERNEL_TRACE_AFTER && stop->point == KERNEL_TRACE_EVENT && kernel_ptrace_after_call(task, regs))
        return KERNEL_TRACE_HELD;
    if (stop->point == KERNEL_TRACE_GROUP) {
        KernelProcessTable *table;
        const KernelPtraceRecord *trace = trace_of(task, &table);
        // Listening, it stays where it parks; else it runs through the job-control stop.
        if (trace && __atomic_load_n(&trace->listening, __ATOMIC_ACQUIRE)) return KERNEL_TRACE_LISTEN;
        stop->group_left = 1;
    }
    return KERNEL_TRACE_DELIVER;
}

int kernel_ptrace_group_stop(KernelTask *task, GuestContext *regs, int signal) {
    (void)regs;
    KernelTraceStop *stop = &task->trace_stop;
    if (!signal) stop->group_reported = stop->group_left = 0; // the job-control stop is over
    KernelProcessTable *table;
    KernelPtraceRecord *trace = trace_of(task, &table);
    if (!trace || !__atomic_load_n(&trace->tracer, __ATOMIC_ACQUIRE) || task->exiting) return 0;
    int seized = __atomic_load_n(&trace->seized, __ATOMIC_RELAXED);
    // As Linux's do_jobctl_trap: a seized thread's trap shows the stop signal while the stop lasts,
    // else SIGTRAP; another's stop is the group-stop, with the stop signal and no siginfo.
    int shown = signal ? signal : LINUX_SIGTRAP;
    int32_t trap = seized ? shown | (KERNEL_PTRACE_EVENT_STOP << 8) : shown;
    stop->number = (uint64_t)-1;
    stop->interrupted = 0;
    stop->restart = GUEST_RESTART_NEVER;
    uint64_t message;
    int32_t carried; // none: a new program takes its execve's event before it can stop so
    int32_t event = take_event(task, table, trace, &message, &carried);
    if (event & KERNEL_PTRACE_SIGNAL) post_self(task, event); // taken as it runs on
    else if (event == KERNEL_PTRACE_EVENT_STOP) {
        if (signal) stop->group_reported = 1;
        return stop_as(task, table, trap, seized ? shown : 0, 0, KERNEL_TRACE_GROUP, KERNEL_TRACE_OUTSIDE, -1);
    } else if (event) {
        return stop_with(task, table, LINUX_SIGTRAP | (event << 8), message, KERNEL_TRACE_GROUP, KERNEL_TRACE_OUTSIDE,
                         -1);
    }
    if (signal && !stop->group_reported && !stop->group_left) {
        stop->group_reported = 1;
        return stop_as(task, table, trap, seized ? shown : 0, 0, KERNEL_TRACE_GROUP, KERNEL_TRACE_OUTSIDE, -1);
    }
    // Listening as the stop ended: it stops again, to tell its tracer (Linux's TRAP_NOTIFY).
    if (!signal && __atomic_load_n(&trace->listening, __ATOMIC_ACQUIRE))
        return stop_as(task, table, trap, shown, 0, KERNEL_TRACE_GROUP, KERNEL_TRACE_OUTSIDE, -1);
    return 0;
}

int kernel_ptrace_clone_event(uint64_t flags) {
    if (flags & LINUX_CLONE_UNTRACED) return 0;
    if (flags & KERNEL_CLONE_VFORK) return KERNEL_PTRACE_EVENT_VFORK;
    return (flags & KERNEL_CSIGNAL) != LINUX_SIGCHLD ? KERNEL_PTRACE_EVENT_CLONE : KERNEL_PTRACE_EVENT_FORK;
}

int kernel_ptrace_inherit(KernelTask *task, int32_t child, int event) {
    KernelProcessTable *table;
    if (!event || !trace_of(task, &table)) return 0;
    // As Linux's ptrace_init_task: a seized tracee's child starts in PTRACE_EVENT_STOP, another's with
    // SIGSTOP pending.
    return kernel_ptable_ptrace_inherit(table, task->tid, child, event, KERNEL_PTRACE_SIGNAL | LINUX_SIGSTOP,
                                        KERNEL_PTRACE_EVENT_STOP);
}

void kernel_ptrace_cloned(KernelTask *task, int32_t parent, int32_t child, int event, int now) {
    KernelProcessTable *table = task->process ? kernel_process_table(task->process) : NULL;
    if (table && kernel_ptable_ptrace_event(table, parent, event, 0, child, -1, now) && !now)
        kernel_observe_exit(task, KERNEL_EXIT_STATE);
}

void kernel_ptrace_forked(KernelTask *task) {
    task->trace_stop = (KernelTraceStop){0};
    atomic_store_explicit(&task->trapped, 0, memory_order_relaxed);
}

KernelPtraceFilters kernel_ptrace_filters(KernelTask *task) {
    KernelPtraceFilters filters = (KernelPtraceFilters)task->trace_stop.filters;
    task->trace_stop.filters = KERNEL_PTRACE_FILTERS_LOOK;
    return filters;
}

void kernel_ptrace_seccomp(KernelTask *task, uint32_t data) {
    KernelTraceStop *stop = &task->trace_stop;
    KernelProcessTable *table;
    const KernelPtraceRecord *trace = trace_of(task, &table);
    // The stop is made on the call's way out (kernel_ptrace_before_call), which its entry asked for
    // (kernel_ptrace_syscall_enter): a call that did not enter as traced has no tracer to stop for.
    if (trace && __atomic_load_n(&trace->tracer, __ATOMIC_ACQUIRE) && stop->in_call &&
        (__atomic_load_n(&trace->options, __ATOMIC_RELAXED) & O_TRACESECCOMP)) {
        stop->before = 1;
        stop->before_event = KERNEL_PTRACE_EVENT_SECCOMP;
        stop->before_message = data;
    }
}

void kernel_ptrace_take_over(KernelTask *to, KernelTask *from) {
    to->trace_stop.in_call = from->trace_stop.in_call;
    to->trace_stop.exit_reported = from->trace_stop.exit_reported;
    to->trace_stop.call = from->trace_stop.call;
    memcpy(to->trace_stop.args, from->trace_stop.args, sizeof(to->trace_stop.args));
    from->trace_stop.in_call = 0;
}

void kernel_ptrace_program_started(KernelTask *task) {
    KernelProcessTable *table;
    const KernelPtraceRecord *trace = trace_of(task, &table);
    if (trace && __atomic_load_n(&trace->event, __ATOMIC_ACQUIRE))
        atomic_store_explicit(&task->trapped, 1u, memory_order_release);
}

void kernel_ptrace_exec(KernelTask *task, int32_t former) {
    KernelProcessTable *table;
    KernelPtraceRecord *trace = trace_of(task, &table);
    if (!trace || !__atomic_load_n(&trace->tracer, __ATOMIC_ACQUIRE)) return;
    uint32_t options = __atomic_load_n(&trace->options, __ATOMIC_RELAXED);
    int32_t event = KERNEL_PTRACE_SIGNAL; // only the call goes on
    if (options & O_TRACEEXEC) event = KERNEL_PTRACE_EVENT_EXEC;
    else if (!__atomic_load_n(&trace->seized, __ATOMIC_RELAXED)) event = KERNEL_PTRACE_SIGNAL | LINUX_SIGTRAP;
    KernelTraceStop *stop = &task->trace_stop;
    int32_t call = stop->in_call ? (int32_t)stop->call : -1;
    kernel_ptable_ptrace_event(table, task->tid, event, 0, event == KERNEL_PTRACE_EVENT_EXEC ? former : 0, call, 0);
    stop->in_call = 0; // the event's from here
    kernel_observe_exit(task, KERNEL_EXIT_STATE);
}

void kernel_ptrace_vfork_done(KernelTask *task, int32_t child) {
    KernelProcessTable *table;
    KernelPtraceRecord *trace = trace_of(task, &table);
    if (!trace || !(__atomic_load_n(&trace->options, __ATOMIC_RELAXED) & O_TRACEVFORKDONE)) return;
    kernel_ptable_ptrace_event(table, task->tid, KERNEL_PTRACE_EVENT_VFORK_DONE, 0, child, -1, 0);
    kernel_observe_exit(task, KERNEL_EXIT_STATE);
}

// ---- The tracer ---------------------------------------------------------------------------------

// The canonical tid of the thread the caller names `visible` (its pid namespace's), or -ESRCH.
static int32_t target_of(KernelTask *task, KernelProcessTable *table, int64_t visible) {
    if ((int32_t)visible <= 0) return -LINUX_ESRCH;
    int32_t target = kernel_ptable_pid_resolve(table, task->process->pid, (int32_t)visible);
    return target > 0 ? target : -LINUX_ESRCH;
}

int kernel_ptrace_may_access(KernelTask *task, int32_t target, int creds) {
    KernelProcessTable *table = kernel_process_table(task->process);
    KernelPidRecord thread, process;
    if (!table) return -LINUX_ESRCH;
    if (kernel_ptable_get(table, target, &thread) || kernel_ptable_get(table, thread.tgid, &process))
        return -LINUX_ESRCH;
    KernelPtraceCredentials cred = kernel_ptrace_credentials(&thread.cred);
    return kernel_ptrace_may_attach(kernel_task_cred(task), &cred, (int)process.dumpable, creds);
}

// Thread `target` of the caller is to stop where it next can (its record's trap): PTRACE_INTERRUPT,
// or with `attach` an attach to a thread in a job-control stop, which Linux's ptrace_attach makes
// stop for its new tracer (JOBCTL_TRAP_STOP). Its process's relay makes it look
// (kernel_signal_trap): a wait it is in ends, a parked thread looks again. 0, or a negative errno.
static int64_t trap(KernelTask *task, KernelProcessTable *table, int32_t target, int attach) {
    int32_t tgid = 0;
    int result = kernel_ptable_ptrace_interrupt(table, task->tid, target, attach, &tgid);
    if (result <= 0) return result;
    KernelRemoteRequest request = {.answerer = KERNEL_REMOTE_MEMORY, .op = KERNEL_REMOTE_TRAP, .target = tgid,
                                   .address = (uint64_t)target};
    int64_t told = kernel_remote_call(task, &request, NULL, NULL, 0);
    // A signal before the relay took it: the call starts again (the trap is set already).
    return told == -LINUX_EINTR ? -LINUX_ERESTARTNOINTR : 0;
}

static int64_t attach(KernelTask *task, KernelProcessTable *table, int64_t pid, int how, uint64_t options) {
    int32_t target = target_of(task, table, pid);
    if (target < 0) return target;
    if (how == KERNEL_PTRACE_SEIZE && (options & ~(uint64_t)SUPPORTED_OPTIONS)) return -LINUX_EINVAL;
    int error = kernel_ptrace_may_access(task, target, KERNEL_PTRACE_REALCREDS);
    if (!error) error = kernel_ptable_ptrace_attach(table, task->tid, target, how, (uint32_t)options,
                                                    kernel_task_cred(task));
    if (!error) trap(task, table, target, 1);
    return error;
}

// What a stopped tracee answered: the bytes that came back.
typedef struct {
    unsigned char data[REGS_CAPACITY];
    uint64_t size;
} Answer;

// The stopped tracee `target` of the caller answers `op` on `address`, with `size` bytes of `input`
// (core/task/remote.h): its result, what came back in *out.
static int ask(KernelTask *task, int32_t target, unsigned op, uint64_t address, const void *input, uint64_t size,
               Answer *out) {
    KernelRemoteRequest request = {.answerer = KERNEL_REMOTE_THREAD, .op = op, .target = target,
                                   .address = address, .size = size};
    int64_t result = kernel_remote_call(task, &request, input, out ? out->data : NULL, out ? sizeof(out->data) : 0);
    if (out) out->size = result < 0 ? 0 : request.size;
    return (int)result;
}

// A register set into the tracer's memory at `out`, `capacity` bytes of it at most: 0 with the
// bytes written in *written, or a negative Linux errno.
static int read_regs(KernelTask *task, int32_t target, uint64_t set, uint32_t view, uint64_t out, uint64_t capacity,
                     uint64_t *written) {
    Answer regs;
    int error = ask(task, target, ASK_GET_REGS, regs_address(set, view), NULL, 0, &regs);
    if (error) return error;
    uint64_t size = regs.size < capacity ? regs.size : capacity;
    if (guest_copy_out(task->process->memory, out, regs.data, (size_t)size)) return -LINUX_EFAULT;
    *written = size;
    return 0;
}

// A register set from the tracer's memory at `in`: its first `size` bytes, the rest as it is.
static int write_regs(KernelTask *task, int32_t target, uint64_t set, uint32_t view, uint64_t in, uint64_t size) {
    Answer regs;
    int error = ask(task, target, ASK_GET_REGS, regs_address(set, view), NULL, 0, &regs);
    if (error) return error;
    if (size > regs.size) size = regs.size;
    // NT_X86_XSTATE takes only the whole XSAVE area (Linux's xstateregs_set: -EFAULT otherwise).
    if (set == LINUX_NT_X86_XSTATE && size < regs.size) return -LINUX_EFAULT;
    if (guest_copy_in(task->process->memory, in, regs.data, (size_t)size)) return -LINUX_EFAULT;
    return ask(task, target, ASK_SET_REGS, regs_address(set, view), regs.data, regs.size, NULL);
}

// PTRACE_PEEKUSER and POKEUSER: a word of the tracer's struct user (x86-64's, or IA-32's struct
// user32 for a 32-bit tracer: GuestAbi.ptrace_user_bytes), as Linux's arch_ptrace and
// compat_arch_ptrace: the registers as the tracer's ABI has them, the debug registers (kept by the
// stopped thread, checked as Linux checks them: GuestAbi.ptrace_debugreg_set), and the rest, which
// reads 0 and cannot be written.
static int user_word(KernelTask *task, int32_t target, uint64_t offset, uint64_t *word, int write) {
    const GuestAbi *abi = task->process->abi;
    unsigned width = guest_machine_is_32bit(abi->machine) ? 4 : 8;
    if (!abi->ptrace_user_bytes || (offset & (width - 1)) || offset >= abi->ptrace_user_bytes) return -LINUX_EIO;
    if (!write) *word = 0;
    if (offset >= abi->ptrace_regs_bytes) {
        int debug = offset >= abi->ptrace_user_debug && offset < abi->ptrace_user_debug + 8 * width;
        if (!debug) return !write ? 0 : -LINUX_EIO;
        uint64_t index = (offset - abi->ptrace_user_debug) / width;
        if (!write) {
            Answer reg;
            int error = ask(task, target, ASK_GET_DEBUGREG, index, NULL, 0, &reg);
            if (!error) memcpy(word, reg.data, width);
            return error;
        }
        uint64_t value = width == 4 ? (uint32_t)*word : *word;
        return ask(task, target, ASK_SET_DEBUGREG, index, &value, sizeof(value), NULL);
    }
    Answer regs;
    uint64_t address = regs_address(LINUX_NT_PRSTATUS, abi->machine);
    int error = ask(task, target, ASK_GET_REGS, address, NULL, 0, &regs);
    if (error || !write) {
        if (!error) memcpy(word, regs.data + offset, width);
        return error;
    }
    memcpy(regs.data + offset, word, width);
    return ask(task, target, ASK_SET_REGS, address, regs.data, regs.size, NULL);
}

// The requests that look at a stopped tracee's memory and registers, or change them.
static int64_t inspect(KernelTask *task, KernelProcessTable *table, int32_t target, int64_t request_number,
                       uint64_t address, uint64_t data) {
    const GuestMemory *memory = task->process->memory;
    const GuestAbi *abi = task->process->abi;
    // A 32-bit tracer's words, addresses and structures are 4 bytes wide (compat_ptrace_request).
    size_t width = kernel_compat_call(task) ? 4 : 8;
    uint64_t word = width == 4 ? (uint32_t)data : data, written;
    int error = kernel_ptable_ptrace_get(table, task->tid, target, 1, NULL);
    if (error) return error;
    switch (request_number) {
    case LINUX_PTRACE_PEEKTEXT: case LINUX_PTRACE_PEEKDATA: case LINUX_PTRACE_POKETEXT:
    case LINUX_PTRACE_POKEDATA: {
        // Its process's memory, which its relay reads and writes (core/task/remote.h), as a debugger
        // does (FOLL_FORCE): what the guest may not read or write too.
        KernelPidRecord thread;
        if (kernel_ptable_get(table, target, &thread)) return -LINUX_ESRCH;
        int peek = request_number == LINUX_PTRACE_PEEKTEXT || request_number == LINUX_PTRACE_PEEKDATA;
        if (peek) word = 0;
        int64_t done = peek ? kernel_remote_read(task, thread.tgid, 0, address, &word, width, 1)
                            : kernel_remote_write(task, thread.tgid, 0, address, &word, width, 1);
        if (done != (int64_t)width) return done < 0 && done != -LINUX_EFAULT ? done : -LINUX_EIO;
        // The raw PEEK stores the word at `data` (the C library's wrapper returns it).
        return peek && guest_copy_out(memory, data, &word, width) ? -LINUX_EFAULT : 0;
    }
    case LINUX_PTRACE_PEEKUSER:
        error = user_word(task, target, address, &word, 0);
        if (error) return error;
        return guest_copy_out(memory, data, &word, width) ? -LINUX_EFAULT : 0;
    case LINUX_PTRACE_POKEUSER:
        return user_word(task, target, address, &word, 1);
    case LINUX_PTRACE_GETREGS: case LINUX_PTRACE_GETFPREGS:
        if (!abi->ptrace_user_bytes) return -LINUX_EIO; // x86's own
        return read_regs(task, target, request_number == LINUX_PTRACE_GETREGS ? LINUX_NT_PRSTATUS : LINUX_NT_PRFPREG,
                         abi->machine, data, UINT64_MAX, &written);
    case LINUX_PTRACE_SETREGS: case LINUX_PTRACE_SETFPREGS:
        if (!abi->ptrace_user_bytes) return -LINUX_EIO;
        return write_regs(task, target, request_number == LINUX_PTRACE_SETREGS ? LINUX_NT_PRSTATUS : LINUX_NT_PRFPREG,
                          abi->machine, data, UINT64_MAX);
    case LINUX_PTRACE_GETREGSET: case LINUX_PTRACE_SETREGSET: {
        // `data` is a struct iovec (a 32-bit tracer's: compat_iovec); GETREGSET shortens its length
        // to what it wrote. The registers are as the tracee's own ABI has them.
        uint64_t iov[2] = {0, 0};
        uint32_t narrow[2];
        if (width == 4 ? guest_copy_in(memory, data, narrow, sizeof(narrow)) : guest_copy_in(memory, data, iov, sizeof(iov)))
            return -LINUX_EFAULT;
        if (width == 4) iov[0] = narrow[0], iov[1] = narrow[1];
        if (address != LINUX_NT_PRSTATUS && address != LINUX_NT_PRFPREG && address != LINUX_NT_X86_XSTATE)
            return -LINUX_EINVAL;
        if (request_number == LINUX_PTRACE_SETREGSET) return write_regs(task, target, address, 0, iov[0], iov[1]);
        error = read_regs(task, target, address, 0, iov[0], iov[1], &written);
        if (error) return error;
        return guest_copy_out(memory, data + width, &written, width) ? -LINUX_EFAULT : 0;
    }
    case LINUX_PTRACE_GET_SYSCALL_INFO: {
        // `address` is the size of the caller's buffer: what fits of the struct goes in; the size
        // the whole would have is returned.
        Answer info;
        error = ask(task, target, ASK_SYSCALL_INFO, 0, NULL, 0, &info);
        if (error) return error;
        uint64_t size = address < info.size ? address : info.size;
        if (guest_copy_out(memory, data, info.data, (size_t)size)) return -LINUX_EFAULT;
        return (int64_t)info.size;
    }
    case LINUX_PTRACE_GETSIGMASK: case LINUX_PTRACE_SETSIGMASK: {
        if (address != sizeof(uint64_t)) return -LINUX_EINVAL; // sizeof(sigset_t)
        if (request_number == LINUX_PTRACE_SETSIGMASK) {
            if (guest_copy_in(memory, data, &word, sizeof(word))) return -LINUX_EFAULT;
            return ask(task, target, ASK_SET_MASK, 0, &word, sizeof(word), NULL);
        }
        Answer mask;
        error = ask(task, target, ASK_GET_MASK, 0, NULL, 0, &mask);
        if (error) return error;
        return guest_copy_out(memory, data, mask.data, sizeof(word)) ? -LINUX_EFAULT : 0;
    }
    }
    return -LINUX_EIO;
}

int64_t kernel_sys_ptrace(KernelTask *task, const uint64_t args[6]) {
    KernelProcessTable *table = kernel_process_table(task->process);
    if (!table) return -LINUX_ENOSYS;
    const GuestMemory *memory = task->process->memory;
    int64_t request = (int64_t)args[0], pid = (int64_t)args[1];
    uint64_t address = args[2], data = args[3];
    if (request == LINUX_PTRACE_TRACEME) {
        KernelPidRecord self;
        if (kernel_ptable_get(table, task->tid, &self)) return -LINUX_ESRCH;
        return kernel_ptable_ptrace_attach(table, 0, task->tid, KERNEL_PTRACE_TRACEME, 0, kernel_task_cred(task));
    }
    if (request == LINUX_PTRACE_ATTACH) return attach(task, table, pid, KERNEL_PTRACE_ATTACH, 0);
    if (request == LINUX_PTRACE_SEIZE) {
        if (address) return -LINUX_EIO;
        return attach(task, table, pid, KERNEL_PTRACE_SEIZE, data);
    }
    int32_t target = target_of(task, table, pid);
    if (target < 0) return target;
    switch (request) {
    case LINUX_PTRACE_KILL: {
        // As Linux: SIGKILL, whether it is stopped or not.
        KernelPidRecord thread;
        if (kernel_ptable_ptrace_get(table, task->tid, target, 0, NULL) || kernel_ptable_get(table, target, &thread))
            return -LINUX_ESRCH;
        const LinuxSignalfdSiginfo kill = {.ssi_signo = LINUX_SIGKILL, .ssi_code = 0x80}; // SI_KERNEL
        kernel_ptable_queue_signal(table, thread.tgid, 0, &kill);
        return 0;
    }
    case LINUX_PTRACE_CONT: case LINUX_PTRACE_DETACH: case LINUX_PTRACE_SYSCALL: case LINUX_PTRACE_SINGLESTEP:
    case LINUX_PTRACE_LISTEN: {
        if (request == LINUX_PTRACE_SINGLESTEP && !task->process->abi->ptrace_single_step) return -LINUX_EIO;
        if (data > MAX_SIGNAL) return -LINUX_EIO;
        int how = request == LINUX_PTRACE_DETACH       ? KERNEL_PTRACE_DETACH
                  : request == LINUX_PTRACE_SYSCALL    ? KERNEL_PTRACE_SYSCALLS
                  : request == LINUX_PTRACE_SINGLESTEP ? KERNEL_PTRACE_SINGLESTEP
                  : request == LINUX_PTRACE_LISTEN     ? KERNEL_PTRACE_LISTEN
                                                       : KERNEL_PTRACE_CONT;
        return kernel_ptable_ptrace_resume(table, task->tid, target, how, (int)data);
    }
    case LINUX_PTRACE_INTERRUPT:
        return trap(task, table, target, 0);
    case LINUX_PTRACE_SETOPTIONS: case LINUX_PTRACE_GETEVENTMSG: case LINUX_PTRACE_GETSIGINFO:
    case LINUX_PTRACE_SETSIGINFO: {
        if (request == LINUX_PTRACE_SETOPTIONS && (data & ~(uint64_t)SUPPORTED_OPTIONS)) return -LINUX_EINVAL;
        // A 32-bit tracer's siginfo is compat_siginfo, its event message a compat_ulong_t.
        int compat = kernel_compat_call(task);
        LinuxSigInfo given;
        if (request == LINUX_PTRACE_SETSIGINFO) {
            LinuxSigInfo32 narrow;
            if (compat ? guest_copy_in(memory, data, &narrow, sizeof(narrow)) : guest_copy_in(memory, data, &given, sizeof(given)))
                return -LINUX_EFAULT;
            if (compat) kernel_siginfo_from_compat(&narrow, &given, 0);
        }
        KernelPtraceRecord *trace;
        int error = kernel_ptable_ptrace_get(table, task->tid, target, 1, &trace);
        if (error) return error;
        uint64_t message = trace->message;
        LinuxSignalfdSiginfo siginfo = trace->siginfo;
        if (request == LINUX_PTRACE_SETOPTIONS) trace->options = (uint32_t)data;
        if (request == LINUX_PTRACE_SETSIGINFO) kernel_siginfo_decode(&given, &trace->siginfo, 0);
        kernel_ptable_ptrace_done(table);
        if (request == LINUX_PTRACE_GETEVENTMSG)
            return guest_copy_out(memory, data, &message, compat ? 4 : sizeof(message)) ? -LINUX_EFAULT : 0;
        if (request == LINUX_PTRACE_GETSIGINFO) {
            if (!siginfo.ssi_signo) return -LINUX_EINVAL; // not a signal-delivery-stop
            LinuxSigInfo out;
            kernel_siginfo_encode(&siginfo, &out);
            if (!compat) return guest_copy_out(memory, data, &out, sizeof(out)) ? -LINUX_EFAULT : 0;
            LinuxSigInfo32 narrow;
            kernel_siginfo_to_compat(&out, &narrow, 0);
            return guest_copy_out(memory, data, &narrow, sizeof(narrow)) ? -LINUX_EFAULT : 0;
        }
        return 0;
    }
    case LINUX_PTRACE_PEEKTEXT: case LINUX_PTRACE_PEEKDATA: case LINUX_PTRACE_PEEKUSER:
    case LINUX_PTRACE_POKETEXT: case LINUX_PTRACE_POKEDATA: case LINUX_PTRACE_POKEUSER:
    case LINUX_PTRACE_GETREGS: case LINUX_PTRACE_SETREGS: case LINUX_PTRACE_GETFPREGS:
    case LINUX_PTRACE_SETFPREGS: case LINUX_PTRACE_GETREGSET: case LINUX_PTRACE_SETREGSET:
    case LINUX_PTRACE_GETSIGMASK: case LINUX_PTRACE_SETSIGMASK: case LINUX_PTRACE_GET_SYSCALL_INFO:
    {
        // A signal before the tracee took the request: the call starts again after it (Linux's are
        // not interrupted, but neither do they wait for another process).
        int64_t result = inspect(task, table, target, request, address, data);
        return result == -LINUX_EINTR ? -LINUX_ERESTARTNOINTR : result;
    }
    default:
        return -LINUX_EIO;
    }
}

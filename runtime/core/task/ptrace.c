// ptrace (core/task/ptrace.h, refactor/32-ptrace.md).

#include "core/task/ptrace.h"

#include "abi/guest_abi.h"
#include "core/linux_errno.h"
#include "core/instance/process_table.h"
#include "core/task/remote.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_process.h"
#include "core/task/sys_signal.h"
#include "core/task/task.h"

#include <stdatomic.h>
#include <string.h>

enum {
    LINUX_PTRACE_TRACEME = 0, LINUX_PTRACE_PEEKTEXT = 1, LINUX_PTRACE_PEEKDATA = 2, LINUX_PTRACE_PEEKUSER = 3,
    LINUX_PTRACE_POKETEXT = 4, LINUX_PTRACE_POKEDATA = 5, LINUX_PTRACE_POKEUSER = 6, LINUX_PTRACE_CONT = 7,
    LINUX_PTRACE_KILL = 8, LINUX_PTRACE_GETREGS = 12, LINUX_PTRACE_SETREGS = 13, LINUX_PTRACE_GETFPREGS = 14,
    LINUX_PTRACE_SETFPREGS = 15, LINUX_PTRACE_ATTACH = 16,
    LINUX_PTRACE_DETACH = 17, LINUX_PTRACE_SETOPTIONS = 0x4200, LINUX_PTRACE_GETEVENTMSG = 0x4201,
    LINUX_PTRACE_GETSIGINFO = 0x4202, LINUX_PTRACE_SETSIGINFO = 0x4203, LINUX_PTRACE_GETREGSET = 0x4204,
    LINUX_PTRACE_SETREGSET = 0x4205, LINUX_PTRACE_SEIZE = 0x4206, LINUX_PTRACE_GETSIGMASK = 0x420a,
    LINUX_PTRACE_SETSIGMASK = 0x420b,
    LINUX_NT_PRSTATUS = 1, LINUX_NT_PRFPREG = 2,
    // PTRACE_O_TRACESYSGOOD through PTRACE_O_TRACESECCOMP, PTRACE_O_EXITKILL, PTRACE_O_SUSPEND_SECCOMP.
    SUPPORTED_OPTIONS = 0x7f | (1 << 20) | (1 << 21),
    LINUX_SIGKILL = 9, LINUX_SIGSTOP = 19, MAX_SIGNAL = 64,
};

// What a tracer asks of its stopped tracee, which the tracee does itself (KernelRemoteRequest.op,
// KERNEL_REMOTE_THREAD); its memory is its process relay's (core/task/remote.h).
enum {
    ASK_GET_REGS = KERNEL_REMOTE_THREAD_OPS, // register set `address` (NT_PRSTATUS, NT_PRFPREG) out
    ASK_SET_REGS, // register set `address` from the input
    ASK_GET_MASK, // its blocked signals
    ASK_SET_MASK,
};
// The largest register set of a guest ABI (AArch64's FP/SIMD: 528 bytes).
enum { REGS_CAPACITY = 576 };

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

// The worker's FS and GS bases of the thread (GUEST_THREAD_BASES): read with `set` 0, else set.
static int thread_bases(KernelTask *task, int set, uint64_t bases[2]) {
    const GuestHost *host = task->process->guest_host;
    if (!host || !host->operation) return set ? -LINUX_EIO : 0;
    const uint64_t args[6] = {(uint64_t)set, (uint64_t)(uintptr_t)bases};
    int64_t result = host->operation(task, GUEST_THREAD_BASES, args);
    return result == -LINUX_ENOSYS && !set ? 0 : (int)result;
}

static int get_regs(Stop *stop, uint64_t set, unsigned char *out, uint64_t *size) {
    const GuestAbi *abi = stop->task->process->abi;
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
    return -LINUX_EINVAL;
}

static int set_regs(Stop *stop, uint64_t set, const unsigned char *in) {
    const GuestAbi *abi = stop->task->process->abi;
    if (set == LINUX_NT_PRFPREG) return abi->ptrace_fpregs_set(stop->regs, in);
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
    case ASK_SET_REGS: return set_regs(stop, request->address, data);
    case ASK_GET_MASK:
        mask = atomic_load_explicit(&task->signal_mask, memory_order_relaxed);
        memcpy(data, &mask, sizeof(mask));
        *size = sizeof(mask);
        return 0;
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
    task->trace_stop.syscall = syscall;
    return 1;
}

int kernel_ptrace_hold(KernelTask *task, struct GuestContext *regs, KernelHoldWait *wait) {
    if (!task->trace_stop.stopped) return 0;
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
    // As Linux's ptrace_signal: the signal the restart passes on; another than the one that stopped
    // it comes from the tracer, unless the tracer gave its siginfo (PTRACE_SETSIGINFO).
    int resume = __atomic_load_n(&trace->resume, __ATOMIC_ACQUIRE);
    if (resume <= 0 || resume > MAX_SIGNAL) return 0;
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

static int64_t attach(KernelTask *task, KernelProcessTable *table, int64_t pid, int how, uint64_t options) {
    int32_t target = target_of(task, table, pid);
    if (target < 0) return target;
    if (how == KERNEL_PTRACE_SEIZE && (options & ~(uint64_t)SUPPORTED_OPTIONS)) return -LINUX_EINVAL;
    int error = kernel_ptrace_may_access(task, target, KERNEL_PTRACE_REALCREDS);
    if (error) return error;
    return kernel_ptable_ptrace_attach(table, task->tid, target, how, (uint32_t)options, kernel_task_cred(task));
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
static int read_regs(KernelTask *task, int32_t target, uint64_t set, uint64_t out, uint64_t capacity,
                     uint64_t *written) {
    Answer regs;
    int error = ask(task, target, ASK_GET_REGS, set, NULL, 0, &regs);
    if (error) return error;
    uint64_t size = regs.size < capacity ? regs.size : capacity;
    if (guest_copy_out(task->process->memory, out, regs.data, (size_t)size)) return -LINUX_EFAULT;
    *written = size;
    return 0;
}

// A register set from the tracer's memory at `in`: its first `size` bytes, the rest as it is.
static int write_regs(KernelTask *task, int32_t target, uint64_t set, uint64_t in, uint64_t size) {
    Answer regs;
    int error = ask(task, target, ASK_GET_REGS, set, NULL, 0, &regs);
    if (error) return error;
    if (size > regs.size) size = regs.size;
    if (guest_copy_in(task->process->memory, in, regs.data, (size_t)size)) return -LINUX_EFAULT;
    return ask(task, target, ASK_SET_REGS, set, regs.data, regs.size, NULL);
}

// PTRACE_PEEKUSER and POKEUSER: a word of x86-64's struct user (GuestAbi.ptrace_user_bytes), as
// Linux's arch_ptrace: the registers, the debug registers (none here: they read 0, and only 0 may
// be written), and the rest, which reads 0 and cannot be written.
static int user_word(KernelTask *task, int32_t target, uint64_t offset, uint64_t *word, int write) {
    const GuestAbi *abi = task->process->abi;
    if (!abi->ptrace_user_bytes || (offset & 7) || offset >= abi->ptrace_user_bytes) return -LINUX_EIO;
    if (offset >= abi->ptrace_regs_bytes) {
        int debug = offset >= abi->ptrace_user_debug && offset < abi->ptrace_user_debug + 8 * 8;
        if (!write) *word = 0;
        return !write || (debug && !*word) ? 0 : -LINUX_EIO;
    }
    Answer regs;
    int error = ask(task, target, ASK_GET_REGS, LINUX_NT_PRSTATUS, NULL, 0, &regs);
    if (error || !write) {
        if (!error) memcpy(word, regs.data + offset, sizeof(*word));
        return error;
    }
    memcpy(regs.data + offset, word, sizeof(*word));
    return ask(task, target, ASK_SET_REGS, LINUX_NT_PRSTATUS, regs.data, regs.size, NULL);
}

// The requests that look at a stopped tracee's memory and registers, or change them.
static int64_t inspect(KernelTask *task, KernelProcessTable *table, int32_t target, int64_t request_number,
                       uint64_t address, uint64_t data) {
    const GuestMemory *memory = task->process->memory;
    const GuestAbi *abi = task->process->abi;
    uint64_t word = data, written;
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
        int64_t done = peek ? kernel_remote_read(task, thread.tgid, 0, address, &word, sizeof(word), 1)
                            : kernel_remote_write(task, thread.tgid, 0, address, &word, sizeof(word), 1);
        if (done != (int64_t)sizeof(word)) return done < 0 && done != -LINUX_EFAULT ? done : -LINUX_EIO;
        // The raw PEEK stores the word at `data` (the C library's wrapper returns it).
        return peek && guest_copy_out(memory, data, &word, sizeof(word)) ? -LINUX_EFAULT : 0;
    }
    case LINUX_PTRACE_PEEKUSER:
        error = user_word(task, target, address, &word, 0);
        if (error) return error;
        return guest_copy_out(memory, data, &word, sizeof(word)) ? -LINUX_EFAULT : 0;
    case LINUX_PTRACE_POKEUSER:
        return user_word(task, target, address, &word, 1);
    case LINUX_PTRACE_GETREGS: case LINUX_PTRACE_GETFPREGS:
        if (!abi->ptrace_user_bytes) return -LINUX_EIO; // x86's own
        return read_regs(task, target, request_number == LINUX_PTRACE_GETREGS ? LINUX_NT_PRSTATUS : LINUX_NT_PRFPREG,
                         data, UINT64_MAX, &written);
    case LINUX_PTRACE_SETREGS: case LINUX_PTRACE_SETFPREGS:
        if (!abi->ptrace_user_bytes) return -LINUX_EIO;
        return write_regs(task, target, request_number == LINUX_PTRACE_SETREGS ? LINUX_NT_PRSTATUS : LINUX_NT_PRFPREG,
                          data, UINT64_MAX);
    case LINUX_PTRACE_GETREGSET: case LINUX_PTRACE_SETREGSET: {
        // `data` is a struct iovec; GETREGSET shortens its length to what it wrote.
        uint64_t iov[2];
        if (guest_copy_in(memory, data, iov, sizeof(iov))) return -LINUX_EFAULT;
        if (address != LINUX_NT_PRSTATUS && address != LINUX_NT_PRFPREG) return -LINUX_EINVAL;
        if (request_number == LINUX_PTRACE_SETREGSET) return write_regs(task, target, address, iov[0], iov[1]);
        error = read_regs(task, target, address, iov[0], iov[1], &written);
        if (error) return error;
        return guest_copy_out(memory, data + sizeof(uint64_t), &written, sizeof(written)) ? -LINUX_EFAULT : 0;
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
    case LINUX_PTRACE_CONT: case LINUX_PTRACE_DETACH:
        if (data > MAX_SIGNAL) return -LINUX_EIO;
        return kernel_ptable_ptrace_resume(table, task->tid, target, request == LINUX_PTRACE_DETACH, (int)data);
    case LINUX_PTRACE_SETOPTIONS: case LINUX_PTRACE_GETEVENTMSG: case LINUX_PTRACE_GETSIGINFO:
    case LINUX_PTRACE_SETSIGINFO: {
        if (request == LINUX_PTRACE_SETOPTIONS && (data & ~(uint64_t)SUPPORTED_OPTIONS)) return -LINUX_EINVAL;
        LinuxSigInfo given;
        if (request == LINUX_PTRACE_SETSIGINFO && guest_copy_in(memory, data, &given, sizeof(given)))
            return -LINUX_EFAULT;
        KernelPtraceRecord *trace;
        int error = kernel_ptable_ptrace_get(table, task->tid, target, 1, &trace);
        if (error) return error;
        uint64_t message = trace->message;
        LinuxSignalfdSiginfo siginfo = trace->siginfo;
        if (request == LINUX_PTRACE_SETOPTIONS) trace->options = (uint32_t)data;
        if (request == LINUX_PTRACE_SETSIGINFO) kernel_siginfo_decode(&given, &trace->siginfo, 0);
        kernel_ptable_ptrace_done(table);
        if (request == LINUX_PTRACE_GETEVENTMSG)
            return guest_copy_out(memory, data, &message, sizeof(message)) ? -LINUX_EFAULT : 0;
        if (request == LINUX_PTRACE_GETSIGINFO) {
            if (!siginfo.ssi_signo) return -LINUX_EINVAL; // not a signal-delivery-stop
            LinuxSigInfo out;
            kernel_siginfo_encode(&siginfo, &out);
            return guest_copy_out(memory, data, &out, sizeof(out)) ? -LINUX_EFAULT : 0;
        }
        return 0;
    }
    case LINUX_PTRACE_PEEKTEXT: case LINUX_PTRACE_PEEKDATA: case LINUX_PTRACE_PEEKUSER:
    case LINUX_PTRACE_POKETEXT: case LINUX_PTRACE_POKEDATA: case LINUX_PTRACE_POKEUSER:
    case LINUX_PTRACE_GETREGS: case LINUX_PTRACE_SETREGS: case LINUX_PTRACE_GETFPREGS:
    case LINUX_PTRACE_SETFPREGS: case LINUX_PTRACE_GETREGSET: case LINUX_PTRACE_SETREGSET:
    case LINUX_PTRACE_GETSIGMASK: case LINUX_PTRACE_SETSIGMASK:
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

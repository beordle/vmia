// ptrace (core/task/ptrace.h, refactor/32-ptrace.md).

#include "core/task/ptrace.h"

#include "abi/guest_abi.h"
#include "core/linux_errno.h"
#include "core/event/kernel_lock.h"
#include "core/instance/process_table.h"
#include "core/mm/mm.h"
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

// What a tracer asks of its stopped tracee (KernelPtraceRequest.op), which the tracee does itself.
enum {
    ASK_PEEK = 1,  // `size` bytes of its memory at `address` into `data`
    ASK_POKE,      // `data` into its memory at `address`, as a debugger writes (FOLL_FORCE)
    ASK_GET_REGS,  // register set `address` (NT_PRSTATUS, NT_PRFPREG) into `data`, `size` its bytes
    ASK_SET_REGS,  // register set `address` from `data`
    ASK_GET_MASK,  // its blocked signals
    ASK_SET_MASK,
};

KernelPtraceCredentials kernel_ptrace_credentials(const KernelCredentials *cred) {
    return (KernelPtraceCredentials){
        .uid = cred->uid, .euid = cred->euid, .suid = cred->suid, .fsuid = cred->fsuid,
        .gid = cred->gid, .egid = cred->egid, .sgid = cred->sgid, .fsgid = cred->fsgid,
        .user_namespace = cred->user_namespace, .permitted = cred->cap_permitted, .effective = cred->cap_effective,
    };
}

int kernel_ptrace_may_attach(const KernelCredentials *tracer, const KernelPtraceCredentials *target, int dumpable) {
    if (tracer->user_namespace != target->user_namespace) return -LINUX_EPERM;
    if (kernel_cred_effective_cap(tracer, KERNEL_CAP_SYS_PTRACE)) return 0;
    if (!dumpable || tracer->uid != target->uid || tracer->uid != target->euid || tracer->uid != target->suid ||
        tracer->gid != target->gid || tracer->gid != target->egid || tracer->gid != target->sgid ||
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

// What Linux's mprotect(2) takes for a region's permissions.
static uint64_t protection_of(unsigned permissions) {
    return (permissions & GUEST_READ ? 1u : 0) | (permissions & GUEST_WRITE ? 2u : 0) |
           (permissions & GUEST_EXEC ? 4u : 0);
}

// A store of the tracer into the thread's memory, as Linux's access_process_vm with FOLL_FORCE: a
// page the guest may not write (its code, for a breakpoint) takes it all the same. Such a page is
// made writable for the store, through the worker's mprotect(2), and its protection put back; with
// the address space locked for writing meanwhile, which no other thread then sees.
static int poke(KernelTask *task, uint64_t address, const void *data, size_t size) {
    const GuestMemory *memory = task->process->memory;
    if (guest_copy_out_prefix(memory, (GuestAddress){address}, data, size) == size) return 0;
    const GuestHost *host = task->process->guest_host;
    if (!host || !host->operation || !memory->page_size) return -LINUX_EIO;
    unsigned held = kernel_lock_widen(task, KSYS_LOCK_ALL);
    uint64_t page_mask = (uint64_t)memory->page_size - 1;
    int result = 0;
    for (size_t done = 0; !result && done < size;) {
        uint64_t at = address + done, page = at & ~page_mask;
        size_t count = (size_t)(page + memory->page_size - at);
        if (count > size - done) count = size - done;
        size_t index;
        if (!mm_find_region(memory, at, &index)) {
            result = -LINUX_EIO;
            break;
        }
        unsigned permissions = memory->regions[index].permissions;
        const unsigned char *bytes = (const unsigned char *)data + done;
        if (!(permissions & GUEST_WRITE)) {
            uint64_t args[6] = {page, memory->page_size, protection_of(permissions | GUEST_WRITE)};
            if (host->operation(task, GUEST_MPROTECT, args)) {
                result = -LINUX_EIO;
                break;
            }
            if (guest_copy_out_prefix(memory, (GuestAddress){at}, bytes, count) != count) result = -LINUX_EIO;
            args[2] = protection_of(permissions);
            host->operation(task, GUEST_MPROTECT, args);
        } else if (guest_copy_out_prefix(memory, (GuestAddress){at}, bytes, count) != count) {
            result = -LINUX_EIO;
        }
        done += count;
    }
    kernel_lock_narrow(task, held);
    return result;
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
// returns (KernelProcessTableHost.wait).
static void answer(Stop *stop, KernelPtraceRequest *request) {
    KernelTask *task = stop->task;
    int result = 0;
    switch (request->op) {
    case ASK_PEEK:
        if (request->size > sizeof(request->data) ||
            guest_copy_in(task->process->memory, request->address, request->data, (size_t)request->size))
            result = -LINUX_EIO;
        break;
    case ASK_POKE:
        result = request->size > sizeof(request->data)
                     ? -LINUX_EIO : poke(task, request->address, request->data, (size_t)request->size);
        break;
    case ASK_GET_REGS: result = get_regs(stop, request->address, request->data, &request->size); break;
    case ASK_SET_REGS: result = set_regs(stop, request->address, request->data); break;
    case ASK_GET_MASK: {
        uint64_t mask = atomic_load_explicit(&task->signal_mask, memory_order_relaxed);
        memcpy(request->data, &mask, sizeof(mask));
        request->size = sizeof(mask);
        break;
    }
    case ASK_SET_MASK: {
        uint64_t mask;
        memcpy(&mask, request->data, sizeof(mask));
        // As Linux: SIGKILL and SIGSTOP cannot be blocked.
        mask &= ~((UINT64_C(1) << (LINUX_SIGKILL - 1)) | (UINT64_C(1) << (LINUX_SIGSTOP - 1)));
        kernel_signal_swap_mask(task, mask);
        break;
    }
    default: result = -LINUX_EIO;
    }
    request->result = result;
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
// A SIGKILL ends the process meanwhile (its default action is the host's, at once).
static int hold_stopped(Stop *stop, KernelProcessTable *table, KernelPtraceRecord *trace, KernelHoldWait *wait) {
    for (;;) {
        uint32_t seen = atomic_load_explicit(&trace->wake, memory_order_acquire);
        if (!__atomic_load_n(&trace->stopped, __ATOMIC_ACQUIRE)) return 0;
        KernelPtraceRequest request;
        if (kernel_ptable_ptrace_asked(table, trace, &request)) {
            answer(stop, &request);
            kernel_ptable_ptrace_answer(table, trace, &request);
            continue;
        }
        if (!table->host || !table->host->wait) return 0;
        *wait = (KernelHoldWait){.wait = wait_wake, .context = table, .word = &trace->wake, .seen = seen,
                                 .deadline_ns = -1};
        return 1;
    }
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

// ptrace_attach's permission: the tracer's real credentials against the target's, and whether its
// process is dumpable.
static int may_attach(KernelTask *task, KernelProcessTable *table, int32_t target) {
    KernelPidRecord thread, process;
    if (kernel_ptable_get(table, target, &thread) || kernel_ptable_get(table, thread.tgid, &process))
        return -LINUX_ESRCH;
    KernelPtraceCredentials cred = kernel_ptrace_credentials(&thread.cred);
    return kernel_ptrace_may_attach(kernel_task_cred(task), &cred, (int)process.dumpable);
}

static int64_t attach(KernelTask *task, KernelProcessTable *table, int64_t pid, int how, uint64_t options) {
    int32_t target = target_of(task, table, pid);
    if (target < 0) return target;
    if (how == KERNEL_PTRACE_SEIZE && (options & ~(uint64_t)SUPPORTED_OPTIONS)) return -LINUX_EINVAL;
    int error = may_attach(task, table, target);
    if (error) return error;
    return kernel_ptable_ptrace_attach(table, task->tid, target, how, (uint32_t)options, kernel_task_cred(task));
}

// The stopped tracee `target` of the caller answers `op` on `address` with `size` bytes of `data`
// (kernel_ptable_ptrace_request): its result, *request as it left it.
static int ask(KernelTask *task, KernelProcessTable *table, int32_t target, KernelPtraceRequest *request,
               unsigned op, uint64_t address, const void *data, uint64_t size) {
    request->op = op;
    request->address = address;
    request->size = size;
    if (data) memcpy(request->data, data, (size_t)size);
    return kernel_ptable_ptrace_request(table, task->tid, target, request);
}

// A register set into the tracer's memory at `out`, `capacity` bytes of it at most: 0 with the
// bytes written in *written, or a negative Linux errno.
static int read_regs(KernelTask *task, KernelProcessTable *table, int32_t target, uint64_t set, uint64_t out,
                     uint64_t capacity, uint64_t *written) {
    KernelPtraceRequest request;
    int error = ask(task, table, target, &request, ASK_GET_REGS, set, NULL, 0);
    if (error) return error;
    uint64_t size = request.size < capacity ? request.size : capacity;
    if (guest_copy_out(task->process->memory, out, request.data, (size_t)size)) return -LINUX_EFAULT;
    *written = size;
    return 0;
}

// A register set from the tracer's memory at `in`: its first `size` bytes, the rest as it is.
static int write_regs(KernelTask *task, KernelProcessTable *table, int32_t target, uint64_t set, uint64_t in,
                      uint64_t size) {
    KernelPtraceRequest request;
    int error = ask(task, table, target, &request, ASK_GET_REGS, set, NULL, 0);
    if (error) return error;
    if (size > request.size) size = request.size;
    if (guest_copy_in(task->process->memory, in, request.data, (size_t)size)) return -LINUX_EFAULT;
    return ask(task, table, target, &request, ASK_SET_REGS, set, NULL, request.size);
}

// PTRACE_PEEKUSER and POKEUSER: a word of x86-64's struct user (GuestAbi.ptrace_user_bytes), as
// Linux's arch_ptrace: the registers, the debug registers (none here: they read 0, and only 0 may
// be written), and the rest, which reads 0 and cannot be written.
static int user_word(KernelTask *task, KernelProcessTable *table, int32_t target, uint64_t offset, uint64_t *word,
                     int write) {
    const GuestAbi *abi = task->process->abi;
    if (!abi->ptrace_user_bytes || (offset & 7) || offset >= abi->ptrace_user_bytes) return -LINUX_EIO;
    if (offset >= abi->ptrace_regs_bytes) {
        int debug = offset >= abi->ptrace_user_debug && offset < abi->ptrace_user_debug + 8 * 8;
        if (!write) *word = 0;
        return !write || (debug && !*word) ? 0 : -LINUX_EIO;
    }
    KernelPtraceRequest request;
    int error = ask(task, table, target, &request, ASK_GET_REGS, LINUX_NT_PRSTATUS, NULL, 0);
    if (error || !write) {
        if (!error) memcpy(word, request.data + offset, sizeof(*word));
        return error;
    }
    memcpy(request.data + offset, word, sizeof(*word));
    return ask(task, table, target, &request, ASK_SET_REGS, LINUX_NT_PRSTATUS, NULL, request.size);
}

// The requests that look at a stopped tracee's memory and registers, or change them.
static int64_t inspect(KernelTask *task, KernelProcessTable *table, int32_t target, int64_t request_number,
                       uint64_t address, uint64_t data) {
    const GuestMemory *memory = task->process->memory;
    const GuestAbi *abi = task->process->abi;
    KernelPtraceRequest request;
    uint64_t word = data, written;
    int error;
    switch (request_number) {
    case LINUX_PTRACE_PEEKTEXT: case LINUX_PTRACE_PEEKDATA:
        error = ask(task, table, target, &request, ASK_PEEK, address, NULL, sizeof(word));
        if (error) return error;
        // The raw call stores the word at `data` (the C library's wrapper returns it).
        return guest_copy_out(memory, data, request.data, sizeof(word)) ? -LINUX_EFAULT : 0;
    case LINUX_PTRACE_POKETEXT: case LINUX_PTRACE_POKEDATA:
        return ask(task, table, target, &request, ASK_POKE, address, &word, sizeof(word));
    case LINUX_PTRACE_PEEKUSER:
        error = user_word(task, table, target, address, &word, 0);
        if (error) return error;
        return guest_copy_out(memory, data, &word, sizeof(word)) ? -LINUX_EFAULT : 0;
    case LINUX_PTRACE_POKEUSER:
        return user_word(task, table, target, address, &word, 1);
    case LINUX_PTRACE_GETREGS: case LINUX_PTRACE_GETFPREGS:
        if (!abi->ptrace_user_bytes) return -LINUX_EIO; // x86's own
        return read_regs(task, table, target,
                         request_number == LINUX_PTRACE_GETREGS ? LINUX_NT_PRSTATUS : LINUX_NT_PRFPREG, data,
                         UINT64_MAX, &written);
    case LINUX_PTRACE_SETREGS: case LINUX_PTRACE_SETFPREGS:
        if (!abi->ptrace_user_bytes) return -LINUX_EIO;
        return write_regs(task, table, target,
                          request_number == LINUX_PTRACE_SETREGS ? LINUX_NT_PRSTATUS : LINUX_NT_PRFPREG, data,
                          UINT64_MAX);
    case LINUX_PTRACE_GETREGSET: case LINUX_PTRACE_SETREGSET: {
        // `data` is a struct iovec; GETREGSET shortens its length to what it wrote.
        uint64_t iov[2];
        if (guest_copy_in(memory, data, iov, sizeof(iov))) return -LINUX_EFAULT;
        if (address != LINUX_NT_PRSTATUS && address != LINUX_NT_PRFPREG) return -LINUX_EINVAL;
        if (request_number == LINUX_PTRACE_SETREGSET) return write_regs(task, table, target, address, iov[0], iov[1]);
        error = read_regs(task, table, target, address, iov[0], iov[1], &written);
        if (error) return error;
        return guest_copy_out(memory, data + sizeof(uint64_t), &written, sizeof(written)) ? -LINUX_EFAULT : 0;
    }
    case LINUX_PTRACE_GETSIGMASK: case LINUX_PTRACE_SETSIGMASK: {
        if (address != sizeof(uint64_t)) return -LINUX_EINVAL; // sizeof(sigset_t)
        if (request_number == LINUX_PTRACE_SETSIGMASK) {
            if (guest_copy_in(memory, data, &word, sizeof(word))) return -LINUX_EFAULT;
            return ask(task, table, target, &request, ASK_SET_MASK, 0, &word, sizeof(word));
        }
        error = ask(task, table, target, &request, ASK_GET_MASK, 0, NULL, 0);
        if (error) return error;
        return guest_copy_out(memory, data, request.data, sizeof(word)) ? -LINUX_EFAULT : 0;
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
        return inspect(task, table, target, request, address, data);
    default:
        return -LINUX_EIO;
    }
}

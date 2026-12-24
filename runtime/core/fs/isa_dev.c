// /dev/vmia-isa (core/fs/isa_dev.h).

#include "isa_dev.h"

#include "../guest.h"
#include "../instance/instance.h"
#include "../linux_errno.h"
#include "../task/task.h"
#include "../task/vfork.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(sizeof(struct vmia_isa_info) == 64, "struct vmia_isa_info");
_Static_assert(sizeof(struct vmia_isa_setup) == 72, "struct vmia_isa_setup");
_Static_assert(sizeof(struct vmia_isa_run) == 832, "struct vmia_isa_run");
_Static_assert(offsetof(struct vmia_isa_run, x) == 24 && offsetof(struct vmia_isa_run, v) == 320, "struct vmia_isa_run");

enum {
    FORWARD_CALLS = 512,
    PSTATE_NZCV = 0xf0000000u,
    SVC_BYTES = 4,
    SA_RESTART_ = 0x10000000,
};

// One open of the device: the calls its requests forward (VMIA_ISA_SETUP), which another thread
// may be reading for its VMIA_ISA_RUN.
typedef struct {
    const KernelIsa *isa;
    _Atomic uint64_t forward[FORWARD_CALLS / 64];
} IsaFile;

static const KernelFileOps isa_ops;

int kernel_isa_file(const GuestFdResource *resource) { return resource && resource->ops == &isa_ops; }

int kernel_isa_pending(const KernelTask *task) { return task->isa && task->isa->pending; }

static int64_t isa_info(const IsaFile *file, const GuestMemory *memory, uint64_t address) {
    struct vmia_isa_info info = {
        .version = VMIA_ISA_VERSION,
        .isas = kernel_current && kernel_current->process && kernel_current->process->machine == file->isa->machine
                    ? file->isa->isas
                    : 0,
        .hwcap = file->isa->hwcap,
        .hwcap2 = file->isa->hwcap2,
        .page_size = (uint32_t)memory->page_size,
        .min_signal_stack = file->isa->min_signal_stack,
    };
    return guest_copy_out(memory, address, &info, sizeof(info)) ? -LINUX_EFAULT : 0;
}

static int64_t isa_setup(IsaFile *file, const GuestMemory *memory, uint64_t address) {
    struct vmia_isa_setup setup;
    if (guest_copy_in(memory, address, &setup, sizeof(setup))) return -LINUX_EFAULT;
    if (setup.size != sizeof(setup) || setup.flags) return -LINUX_EINVAL;
    for (unsigned word = 0; word < FORWARD_CALLS / 64; ++word)
        atomic_store_explicit(&file->forward[word], setup.forward[word], memory_order_relaxed);
    return 0;
}

// Takes the state for the host to run. Nothing of it is a host address or a privilege: the code
// runs over the caller's own memory with the caller's own credentials, and where pc and sp point is
// found out by running (a fault). FPCR and FPSR are taken as the instructions that write them take
// them, any value.
static int64_t isa_run(const IsaFile *file, const GuestMemory *memory, uint64_t address) {
    KernelTask *task = kernel_current;
    if (!task || !task->process) return -LINUX_EINVAL;
    if (task->process->machine != file->isa->machine) return -LINUX_ENOTTY; // no second instruction set (VMIA_ISA_INFO)
    // The thread is in the other instruction set already (its code made this request), or runs a
    // vfork child, whose end gives the thread back its parent's registers.
    if ((task->isa && task->isa->running) || kernel_vfork_active(task->process)) return -LINUX_EBUSY;
    struct vmia_isa_run run;
    if (guest_copy_in(memory, address, &run, sizeof(run))) return -LINUX_EFAULT;
    if (run.size != sizeof(run) || run.flags || run.reserved || (run.pstate & ~(uint64_t)PSTATE_NZCV))
        return -LINUX_EINVAL;
    if (guest_memory_prefix(memory, (GuestAddress){address}, sizeof(run), GUEST_WRITE) != sizeof(run))
        return -LINUX_EFAULT;
    KernelIsaThread *isa = task->isa;
    if (!isa && !(isa = task->isa = calloc(1, sizeof(*isa)))) return -LINUX_ENOMEM;
    isa->run = run;
    isa->run.exit_reason = isa->run.exit_info = 0;
    isa->run.exit_addr = 0;
    isa->user = address;
    for (unsigned word = 0; word < FORWARD_CALLS / 64; ++word)
        isa->forward[word] = atomic_load_explicit(&file->forward[word], memory_order_relaxed);
    isa->interrupted = 0;
    isa->pending = 1;
    return 0;
}

static int64_t isa_ioctl(void *object, const GuestMemory *memory, uint32_t request, uint64_t argument) {
    IsaFile *file = object;
    switch (request) {
    case VMIA_ISA_INFO: return isa_info(file, memory, argument);
    case VMIA_ISA_SETUP: return isa_setup(file, memory, argument);
    case VMIA_ISA_RUN: return isa_run(file, memory, argument);
    default: return -LINUX_ENOTTY;
    }
}

static int64_t isa_no_read(void *object, void *data, size_t size, unsigned flags) {
    (void)object, (void)data, (void)size, (void)flags;
    return -LINUX_EINVAL;
}

static int64_t isa_no_write(void *object, const void *data, size_t size, unsigned flags) {
    (void)object, (void)data, (void)size, (void)flags;
    return -LINUX_EINVAL;
}

static int isa_stat_file(void *object, KernelStat *out) {
    (void)object;
    kernel_isa_stat(out);
    return 0;
}

static void isa_close(void *object) { free(object); }

// A fork's child has its own copy of the forwarded calls (tests/core/test_scope.c): Linux would
// share them with the description. A bridge sets them once, before anything forks.
static const KernelFileOps isa_ops = {
    .scope = KSCOPE_PROCESS,
    .concurrent = 1,
    .read = isa_no_read,
    .write = isa_no_write,
    .stat = isa_stat_file,
    .ioctl_guest = isa_ioctl,
    .close = isa_close,
};

void kernel_isa_stat(KernelStat *out) {
    memset(out, 0, sizeof(*out));
    out->ino = KERNEL_ISA_INO;
    out->mode = 0020666u;
    out->nlink = 1;
    out->rdev_major = KERNEL_ISA_MAJOR;
    out->rdev_minor = KERNEL_ISA_MINOR;
    out->rdev = ((uint64_t)out->rdev_major << 8) | out->rdev_minor;
}

int kernel_isa_open(Instance *instance, uint64_t kflags, KernelOpened *out) {
    if (!instance || !instance->isa) return -LINUX_ENOENT;
    if (kflags & KOPEN_DIRECTORY) return -LINUX_ENOTDIR;
    IsaFile *file = calloc(1, sizeof(*file));
    if (!file) return -LINUX_ENOMEM;
    file->isa = instance->isa;
    *out = (KernelOpened){.resource = {.ops = &isa_ops, .metadata = file}};
    return 0;
}

void kernel_isa_begin(KernelTask *task) {
    task->isa->pending = 0;
    task->isa->running = 1;
}

// The calls that go on from the caller's registers (a new thread's or process's start, a new
// program's, a signal frame's): the kernel has none of the other instruction set to give them.
static int needs_registers(uint64_t number) {
    return number == 220 /* clone */ || number == 435 /* clone3 */ || number == 221 /* execve */ ||
           number == 281 /* execveat */ || number == 139 /* rt_sigreturn */;
}

int kernel_isa_syscall(const KernelThreadHost *host, KernelTask *task, uint64_t number, const uint64_t args[6],
                       int64_t *value) {
    KernelIsaThread *isa = task->isa;
    if (number < FORWARD_CALLS && (isa->forward[number / 64] >> (number % 64) & 1)) return KERNEL_ISA_FORWARDED;
    if (needs_registers(number)) {
        *value = -LINUX_ENOSYS;
        return KERNEL_ISA_RETURNED;
    }
    // No registers of the process's ABI are the call's: its result and its restart are the run's
    // (below), and what a call does with the caller's registers (a tracer's stops) it does not do.
    GuestSyscall call = {.number = number, .args = {args[0], args[1], args[2], args[3], args[4], args[5]}};
    GuestContext *own = task->regs; // the thread's registers, which wait in the request
    task->call_machine = GUEST_AARCH64;
    GuestSyscallResult result = linux_aarch64_syscall(task, &call);
    task->call_machine = 0;
    task->regs = own;
    int no_restart = task->syscall_no_restart;
    task->syscall_no_restart = 0;
    GuestRestart restart = GUEST_RESTART_NEVER;
    if (!result.exited && (result.value == -LINUX_EINTR || result.value == -LINUX_ERESTARTNOINTR)) {
        const KernelIsa *of = task->process->instance ? task->process->instance->isa : NULL;
        restart = result.value == -LINUX_ERESTARTNOINTR ? GUEST_RESTART_ALWAYS
                  : no_restart || !of                   ? GUEST_RESTART_NEVER
                                                        : of->restart_kind(number);
        result.value = -LINUX_EINTR;
    }
    kernel_thread_syscall_end_bare(host, task, result); // the thread's end, or the process's: no return
    *value = result.value;
    if (restart == GUEST_RESTART_NEVER) return KERNEL_ISA_RETURNED;
    isa->interrupted = 1;
    isa->restart = (uint8_t)restart;
    isa->restart_x0 = args[0];
    return KERNEL_ISA_INTERRUPTED;
}

void kernel_isa_exit(KernelTask *task, uint32_t reason, uint32_t info, uint64_t address) {
    KernelIsaThread *isa = task->isa;
    // An interrupted call starts again, unless a handler says otherwise (kernel_isa_handler): back to
    // its svc, x0 as it found it (x8 still holds its number).
    if (isa->interrupted) {
        isa->run.pc -= SVC_BYTES;
        isa->run.x[0] = isa->restart_x0;
    }
    isa->run.exit_reason = reason;
    isa->run.exit_info = info;
    isa->run.exit_addr = address;
}

int64_t kernel_isa_end(KernelTask *task, int64_t error) {
    KernelIsaThread *isa = task->isa;
    isa->running = 0;
    if (error) return error;
    return guest_copy_out(task->process->memory, isa->user, &isa->run, sizeof(isa->run)) ? -LINUX_EFAULT : 0;
}

void kernel_isa_settled(KernelTask *task) {
    if (task->isa) task->isa->interrupted = 0;
}

void kernel_isa_handler(KernelTask *task, uint64_t flags) {
    KernelIsaThread *isa = task->isa;
    if (!isa->interrupted) return;
    isa->interrupted = 0;
    if (isa->restart == GUEST_RESTART_ALWAYS || (isa->restart == GUEST_RESTART_SA_RESTART && (flags & SA_RESTART_)))
        return;
    // The call returns EINTR into this handler's return: the structure was written with it starting
    // again (kernel_isa_exit), in memory that has not changed since (the locks were held).
    const GuestMemory *memory = task->process->memory;
    isa->run.pc += SVC_BYTES;
    isa->run.x[0] = (uint64_t)(int64_t)-LINUX_EINTR;
    (void)guest_copy_out(memory, isa->user + offsetof(struct vmia_isa_run, x), &isa->run.x[0], sizeof(isa->run.x[0]));
    (void)guest_copy_out(memory, isa->user + offsetof(struct vmia_isa_run, pc), &isa->run.pc, sizeof(isa->run.pc));
}

void kernel_isa_release(KernelTask *task) {
    free(task->isa);
    task->isa = NULL;
}

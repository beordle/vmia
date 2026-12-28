#include "core/task/seccomp.h"
#include "core/task/observe.h"
#include "core/task/ptrace.h"
#include "abi/guest_abi.h"
#include "core/linux_errno.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_process.h"
#include "core/task/sys_signal.h"
#include "core/snapshot/snapshot.h"

#include <stdlib.h>

typedef struct {
    uint16_t code;
    uint8_t jt, jf;
    uint32_t k;
} FilterInsn;

typedef struct {
    uint16_t length;
    uint64_t instructions;
} FilterProgram;

typedef struct {
    int32_t nr;
    uint32_t arch;
    uint64_t ip;
    uint64_t args[6];
} FilterInput;

_Static_assert(sizeof(FilterInsn) == 8, "Linux sock_filter");
_Static_assert(sizeof(FilterProgram) == 16 && offsetof(FilterProgram, instructions) == 8, "Linux sock_fprog");
_Static_assert(sizeof(FilterInput) == 64, "Linux seccomp_data");

enum {
    LD_IMM = 0x00, LDX_IMM = 0x01, ST = 0x02, STX = 0x03,
    LD_ABS = 0x20, LD_MEM = 0x60, LDX_MEM = 0x61, LD_LEN = 0x80, LDX_LEN = 0x81,
    RET_K = 0x06, RET_A = 0x16, TAX = 0x07, TXA = 0x87,
    CLASS_MASK = 7, ALU_CLASS = 4, JMP_CLASS = 5,
    OP_MASK = 0xf0, SOURCE_X = 8,
    ADD = 0x00, SUB = 0x10, MUL = 0x20, DIV = 0x30, OR = 0x40, AND = 0x50,
    LSH = 0x60, RSH = 0x70, NEG = 0x80, MOD = 0x90, XOR = 0xa0,
    JEQ = 0x10, JGT = 0x20, JGE = 0x30, JSET = 0x40,
    JMP_JA = JMP_CLASS, JMP_JEQ = JMP_CLASS | JEQ, JMP_JGT = JMP_CLASS | JGT,
    JMP_JGE = JMP_CLASS | JGE, JMP_JSET = JMP_CLASS | JSET,
    MAX_INSNS = 4096, MAX_FILTER_PATH = 32768, STACK_COST = 4, SCRATCH_WORDS = 16,
    SET_MODE_FILTER = 1, GET_ACTION_AVAIL = 2, MODE_FILTER = 2,
    TSYNC = 1 << 0, SPEC_ALLOW = 1 << 2, TSYNC_ESRCH = 1 << 4,
#undef SYS_SECCOMP
    GUEST_SIGSYS = 31, SYS_SECCOMP = 1, MAX_ERRNO = 4095,
};

#define KILL_PROCESS UINT32_C(0x80000000)
#define KILL_THREAD  UINT32_C(0x00000000)
#define TRAP         UINT32_C(0x00030000)
#define ERRNO        UINT32_C(0x00050000)
#define USER_NOTIF   UINT32_C(0x7fc00000)
#define TRACE        UINT32_C(0x7ff00000)
#define LOG          UINT32_C(0x7ffc0000)
#define ALLOW        UINT32_C(0x7fff0000)
#define ACTION_MASK  UINT32_C(0xffff0000)

typedef struct KernelSeccompFilter {
    _Atomic unsigned refs;
    struct KernelSeccompFilter *parent;
    unsigned length, path_length;
    FilterInsn insns[];
} KernelSeccompFilter;

KernelSeccompFilter *kernel_seccomp_retain(KernelSeccompFilter *filter) {
    if (filter) atomic_fetch_add_explicit(&filter->refs, 1, memory_order_relaxed);
    return filter;
}

void kernel_seccomp_release(KernelSeccompFilter *filter) {
    while (filter && atomic_fetch_sub_explicit(&filter->refs, 1, memory_order_acq_rel) == 1) {
        KernelSeccompFilter *parent = filter->parent;
        free(filter);
        filter = parent;
    }
}

void kernel_seccomp_clear(KernelTask *task) {
    kernel_seccomp_release(atomic_exchange_explicit(&task->seccomp, NULL, memory_order_relaxed));
}

void kernel_seccomp_after_fork(KernelProcess *process, KernelTask *survivor) {
    for (KernelTask *task = process->tasks; task; task = task->next_task)
        if (task != survivor) kernel_seccomp_clear(task);
}

static int valid_alu(FilterInsn insn) {
    unsigned source_x = insn.code & SOURCE_X;
    switch (insn.code & OP_MASK) {
    case ADD: case SUB: case MUL: case OR: case AND: case XOR: return 1;
    case DIV: case MOD: return source_x || insn.k != 0;
    case LSH: case RSH: return source_x || insn.k < 32;
    case NEG: return !source_x;
    default: return 0;
    }
}

// All transfers move forward. At each join, a scratch load may use only words written
// along every incoming path. Unreachable instructions still have to be legal cBPF.
static int verify(const FilterInsn *insns, unsigned length) {
    uint16_t written[MAX_INSNS];
    for (unsigned i = 0; i < length; ++i) written[i] = UINT16_MAX;
    written[0] = 0;
    for (unsigned i = 0; i < length; ++i) {
        FilterInsn insn = insns[i];
        unsigned left = length - i - 1;
        uint16_t mask = written[i];
        if (insn.code > 0xff) return 0;
        switch (insn.code) {
        case LD_IMM: case LDX_IMM: case LD_LEN: case LDX_LEN: case TAX: case TXA:
            break;
        case LD_ABS:
            if (insn.k % 4 || insn.k >= sizeof(FilterInput)) return 0;
            break;
        case LD_MEM: case LDX_MEM:
            if (insn.k >= SCRATCH_WORDS || !(mask & (1u << insn.k))) return 0;
            break;
        case ST: case STX:
            if (insn.k >= SCRATCH_WORDS) return 0;
            mask |= (uint16_t)(1u << insn.k);
            break;
        case RET_K: case RET_A:
            continue;
        case JMP_JA:
            if (insn.k >= left) return 0;
            written[i + 1 + insn.k] &= mask;
            continue;
        default:
            if ((insn.code & CLASS_MASK) == ALU_CLASS && valid_alu(insn)) break;
            switch (insn.code & ~SOURCE_X) {
            case JMP_JEQ: case JMP_JGT: case JMP_JGE: case JMP_JSET:
                if (insn.jt >= left || insn.jf >= left) return 0;
                written[i + 1 + insn.jt] &= mask;
                written[i + 1 + insn.jf] &= mask;
                continue;
            default:
                return 0;
            }
        }
        if (left) written[i + 1] &= mask;
    }
    return insns[length - 1].code == RET_K || insns[length - 1].code == RET_A;
}

// The input is a Linux little-endian record, independent of the worker's syscall ABI.
static uint32_t input_word(const FilterInput *input, unsigned offset) {
    if (offset == 0) return (uint32_t)input->nr;
    if (offset == 4) return input->arch;
    uint64_t word = offset < 16 ? input->ip : input->args[(offset - 16) / 8];
    return (uint32_t)(word >> (offset % 8 ? 32 : 0));
}

static uint32_t evaluate(const KernelSeccompFilter *filter, const FilterInput *input) {
    uint32_t a = 0, x = 0, words[SCRATCH_WORDS] = {0};
    for (unsigned i = 0; i < filter->length; ++i) {
        FilterInsn insn = filter->insns[i];
        uint32_t operand = insn.code & SOURCE_X ? x : insn.k;
        switch (insn.code) {
        case LD_IMM: a = insn.k; break;
        case LDX_IMM: x = insn.k; break;
        case LD_LEN: a = sizeof(*input); break;
        case LDX_LEN: x = sizeof(*input); break;
        case LD_ABS: a = input_word(input, insn.k); break;
        case LD_MEM: a = words[insn.k]; break;
        case LDX_MEM: x = words[insn.k]; break;
        case ST: words[insn.k] = a; break;
        case STX: words[insn.k] = x; break;
        case TAX: x = a; break;
        case TXA: a = x; break;
        case RET_K: return insn.k;
        case RET_A: return a;
        case JMP_JA: i += insn.k; break;
        default:
            if ((insn.code & CLASS_MASK) == JMP_CLASS) {
                switch (insn.code & OP_MASK) {
                case JEQ: i += a == operand ? insn.jt : insn.jf; break;
                case JGT: i += a > operand ? insn.jt : insn.jf; break;
                case JGE: i += a >= operand ? insn.jt : insn.jf; break;
                case JSET: i += (a & operand) ? insn.jt : insn.jf; break;
                }
                break;
            }
            switch (insn.code & OP_MASK) {
            case ADD: a += operand; break;
            case SUB: a -= operand; break;
            case MUL: a *= operand; break;
            case DIV: if (!operand) return KILL_THREAD; a /= operand; break;
            case MOD: if (!operand) return KILL_THREAD; a %= operand; break;
            case OR: a |= operand; break;
            case AND: a &= operand; break;
            case XOR: a ^= operand; break;
            case NEG: a = 0u - a; break;
            case LSH: a <<= operand & 31; break;
            case RSH: a >>= operand & 31; break;
            }
        }
    }
    return KILL_PROCESS;
}

static int known_action(uint32_t action) {
    switch (action) {
    case KILL_PROCESS: case KILL_THREAD: case TRAP: case ERRNO: case USER_NOTIF:
    case TRACE: case LOG: case ALLOW:
        return 1;
    default:
        return 0;
    }
}

static int is_ancestor(const KernelSeccompFilter *base, const KernelSeccompFilter *head) {
    if (!base) return 1;
    while (head && head != base) head = head->parent;
    return head != NULL;
}

int kernel_seccomp_mode(const KernelTask *task) {
    return atomic_load_explicit(&task->seccomp, memory_order_acquire) ? MODE_FILTER : 0;
}

unsigned kernel_seccomp_filters(const KernelTask *task) {
    unsigned count = 0;
    for (const KernelSeccompFilter *filter = atomic_load_explicit(&task->seccomp, memory_order_acquire); filter;
         filter = filter->parent)
        ++count;
    return count;
}

void kernel_seccomp_sync_creds(KernelTask *task) {
    if (!atomic_load_explicit(&task->seccomp_sync_nnp, memory_order_acquire) ||
        kernel_task_cred(task)->no_new_privs) return;
    KernelCredentials cred = *kernel_task_cred(task);
    cred.no_new_privs = 1;
    kernel_cred_commit(task, &cred);
}

static void set_filter(KernelTask *task, KernelSeccompFilter *filter, int nnp) {
    if (nnp) atomic_store_explicit(&task->seccomp_sync_nnp, 1, memory_order_release);
    kernel_seccomp_retain(filter);
    kernel_seccomp_release(atomic_exchange_explicit(&task->seccomp, filter, memory_order_acq_rel));
    kernel_observe_mark(task); // its calls go through the filter from the next one on
}

int64_t kernel_seccomp(KernelTask *task, uint32_t operation, uint32_t flags, uint64_t address) {
    if (operation == GET_ACTION_AVAIL) {
        uint32_t action;
        if (flags) return -LINUX_EINVAL;
        if (guest_copy_in(task->process->memory, address, &action, sizeof(action))) return -LINUX_EFAULT;
        return known_action(action) && action != USER_NOTIF && action != LOG && action != TRACE ? 0 : -LINUX_ENOTSUP;
    }
    if (operation != SET_MODE_FILTER || (flags & ~(TSYNC | SPEC_ALLOW | TSYNC_ESRCH))) return -LINUX_EINVAL;
    const KernelCredentials *cred = kernel_task_cred(task);
    if (!cred->no_new_privs && !kernel_cred_effective_cap(cred, KERNEL_CAP_SYS_ADMIN)) return -LINUX_EACCES;
    FilterProgram program;
    GuestMemory *memory = task->process->memory;
    if (guest_copy_in(memory, address, &program, sizeof(program))) return -LINUX_EFAULT;
    if (!program.length || program.length > MAX_INSNS) return -LINUX_EINVAL;

    KernelSeccompFilter *parent = atomic_load_explicit(&task->seccomp, memory_order_acquire);
    unsigned path_length = program.length + (parent ? parent->path_length + STACK_COST : 0);
    if (path_length > MAX_FILTER_PATH) return -LINUX_ENOMEM;
    size_t size = program.length * sizeof(FilterInsn);
    KernelSeccompFilter *filter = malloc(sizeof(*filter) + size);
    if (!filter) return -LINUX_ENOMEM;
    if (guest_copy_in(memory, program.instructions, filter->insns, size)) {
        free(filter);
        return -LINUX_EFAULT;
    }
    if (!verify(filter->insns, program.length)) {
        free(filter);
        return -LINUX_EINVAL;
    }

    // Install and thread membership are ordered by the process's SIGNAL lock.
    if (flags & TSYNC) {
        if (task->process->vfork_children) {
            free(filter);
            return -LINUX_EBUSY;
        }
        for (KernelTask *other = task->process->tasks; other; other = other->next_task) {
            if (other->exiting || is_ancestor(atomic_load(&other->seccomp), parent)) continue;
            free(filter);
            return flags & TSYNC_ESRCH ? -LINUX_ESRCH : kernel_gettid(other);
        }
    }
    atomic_init(&filter->refs, 1);
    filter->parent = kernel_seccomp_retain(parent);
    filter->length = program.length;
    filter->path_length = path_length;
    if (flags & TSYNC) {
        for (KernelTask *other = task->process->tasks; other; other = other->next_task)
            if (other != task && !other->exiting) set_filter(other, filter, cred->no_new_privs);
    }
    set_filter(task, filter, 0);
    kernel_seccomp_release(filter);
    return 0;
}

int kernel_seccomp_check(KernelTask *task, GuestMachine machine, const GuestSyscall *call, GuestSyscallResult *result) {
    // A concurrent TSYNC can only replace this node with a descendant that keeps it alive.
    KernelSeccompFilter *filter = atomic_load_explicit(&task->seccomp, memory_order_acquire);
    if (!filter) return 0;
    // A call its tracer let run again: the filters' second look, or none once they let it run.
    KernelPtraceFilters look = kernel_ptrace_filters(task);
    if (look == KERNEL_PTRACE_FILTERS_PASSED) return 0;
    FilterInput input = {
        .nr = (int32_t)call->number,
        .arch = machine == GUEST_AARCH64 ? UINT32_C(0xc00000b7)
                : machine == GUEST_I386   ? UINT32_C(0x40000003) // AUDIT_ARCH_I386: IA-32's numbers
                : machine == GUEST_AARCH32 ? UINT32_C(0x40000028) // AUDIT_ARCH_ARM: ARM's EABI numbers
                                          : UINT32_C(0xc000003e),
    };
    if (call->regs && task->process->abi && task->process->abi->program_counter)
        input.ip = task->process->abi->program_counter(call->regs);
    for (unsigned i = 0; i < 6; ++i) input.args[i] = call->args[i];
    uint32_t decision = ALLOW;
    for (; filter; filter = filter->parent) {
        uint32_t action = evaluate(filter, &input);
        if (!known_action(action & ACTION_MASK)) action = KILL_PROCESS;
        if ((int32_t)(action & ACTION_MASK) < (int32_t)(decision & ACTION_MASK)) decision = action;
    }
    unsigned data = decision & 0xffff;
    switch (decision & ACTION_MASK) {
    case ALLOW: case LOG:
        return 0;
    case ERRNO:
        *result = (GuestSyscallResult){.value = -(int64_t)(data > MAX_ERRNO ? MAX_ERRNO : data)};
        return 1;
    case TRACE:
        if (look == KERNEL_PTRACE_FILTERS_AGAIN) return 0; // as its tracer left it (recheck_after_trace)
        kernel_ptrace_seccomp(task, data);
        *result = (GuestSyscallResult){.value = -LINUX_ENOSYS};
        return 1;
    case USER_NOTIF:
        *result = (GuestSyscallResult){.value = -LINUX_ENOSYS};
        return 1;
    case TRAP:
        task->seccomp_trap = (LinuxSignalfdSiginfo){
            .ssi_signo = GUEST_SIGSYS, .ssi_code = SYS_SECCOMP, .ssi_errno = (int32_t)data,
            .ssi_syscall = input.nr, .ssi_arch = input.arch, .ssi_call_addr = input.ip,
        };
        kernel_observe_exit(task, KERNEL_EXIT_STATE); // raised as the call returns (kernel_syscall_exit)
        // Linux rolls the result register back to its value at the syscall instruction.
        // On AArch64 and AArch32 (arm64's syscall_rollback) that is the first argument's.
        *result = (GuestSyscallResult){.value = machine == GUEST_AARCH64 || machine == GUEST_AARCH32 ? (int64_t)input.args[0]
                                                                                                 : (int64_t)call->number};
        return 1;
    case KILL_THREAD:
        kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
        for (KernelTask *other = task->process->tasks; other; other = other->next_task) {
            if (other == task || other->exiting) continue;
            *result = (GuestSyscallResult){.exited = GUEST_EXIT_THREAD, .value = 128 + GUEST_SIGSYS};
            return 1;
        }
        break;
    }
    kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
    kernel_signal_fatal(task->process, GUEST_SIGSYS);
    // An inline vfork child records the fatal signal and the worker returns to its parent.
    *result = (GuestSyscallResult){.value = -LINUX_ENOSYS};
    return 1;
}

void kernel_seccomp_snapshot_save(const KernelTask *task, SnapshotWriter *out) {
    const KernelSeccompFilter *head = atomic_load_explicit(&task->seccomp, memory_order_acquire);
    uint32_t count = 0;
    for (const KernelSeccompFilter *f = head; f; f = f->parent) ++count;
    snapshot_put_u32(out, count);
    if (!count) return;
    const KernelSeccompFilter **chain = calloc(count, sizeof(*chain));
    if (!chain) { out->error = -LINUX_ENOMEM; return; }
    uint32_t index = count;
    for (const KernelSeccompFilter *f = head; f; f = f->parent) chain[--index] = f;
    // Emit oldest -> newest so restore rebuilds the exact parent chain.
    for (uint32_t i = 0; i < count; ++i) {
        const KernelSeccompFilter *f = chain[i];
        snapshot_put_u16(out, (uint16_t)f->length);
        for (unsigned j = 0; j < f->length; ++j) {
            snapshot_put_u16(out, f->insns[j].code);
            snapshot_put_u8(out, f->insns[j].jt);
            snapshot_put_u8(out, f->insns[j].jf);
            snapshot_put_u32(out, f->insns[j].k);
        }
    }
    free(chain);
}

int kernel_seccomp_snapshot_restore(KernelTask *task, SnapshotReader *in) {
    uint32_t count = snapshot_get_u32(in);
    if (in->error) return in->error;
    if (!count) return 0;
    if (count > MAX_FILTER_PATH / STACK_COST) return -LINUX_EINVAL;
    KernelSeccompFilter *head = NULL;
    for (uint32_t i = 0; i < count; ++i) {
        uint16_t length = snapshot_get_u16(in);
        if (in->error || !length || length > MAX_INSNS) {
            kernel_seccomp_release(head);
            return -LINUX_EINVAL;
        }
        unsigned path_length = (head ? head->path_length : 0) + length + STACK_COST;
        if (path_length > MAX_FILTER_PATH) {
            kernel_seccomp_release(head);
            return -LINUX_EINVAL;
        }
        KernelSeccompFilter *f = malloc(sizeof(*f) + (size_t)length * sizeof(FilterInsn));
        if (!f) {
            kernel_seccomp_release(head);
            return -LINUX_ENOMEM;
        }
        atomic_init(&f->refs, 1);
        f->parent = head;
        f->length = length;
        f->path_length = path_length;
        for (unsigned j = 0; j < length; ++j) {
            f->insns[j].code = snapshot_get_u16(in);
            f->insns[j].jt = snapshot_get_u8(in);
            f->insns[j].jf = snapshot_get_u8(in);
            f->insns[j].k = snapshot_get_u32(in);
        }
        if (in->error || !verify(f->insns, length)) {
            kernel_seccomp_release(f);
            return -LINUX_EINVAL;
        }
        head = f;
    }
    kernel_seccomp_clear(task);
    atomic_store_explicit(&task->seccomp, head, memory_order_release);
    return 0;
}

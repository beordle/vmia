// What the guest sees of its threads' scheduling (sys_sched.h): Linux's checks and encodings, over
// the process table's per-thread record (KernelPidSched).

#include "core/task/sys_sched.h"

#include "core/fs/cgroup.h"
#include "core/fs/kernfs.h"
#include "core/instance/process_table.h"
#include "core/linux_errno.h"
#include "core/task/cred.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_process.h"

#include <string.h>

enum {
    SCHED_DEADLINE_ = 6,
    SCHED_RESET_ON_FORK_ = 0x40000000,
    // struct sched_attr's sched_flags.
    SCHED_FLAG_RESET_ON_FORK_ = 0x01,
    SCHED_FLAG_RECLAIM_ = 0x02,
    SCHED_FLAG_DL_OVERRUN_ = 0x04,
    SCHED_FLAG_KEEP_POLICY_ = 0x08,
    SCHED_FLAG_KEEP_PARAMS_ = 0x10,
    SCHED_FLAG_UTIL_CLAMP_ = 0x60,
    SCHED_FLAG_ALL_ = 0x7f,
    SCHED_ATTR_SIZE_VER0_ = 48, // without the utilization clamps
    MAX_RT_PRIO_ = 100,
    // ioprio: class << 13 | data, the data's low 3 bits the level.
    IOPRIO_CLASS_NONE_ = 0,
    IOPRIO_CLASS_RT_ = 1,
    IOPRIO_CLASS_BE_ = 2,
    IOPRIO_CLASS_IDLE_ = 3,
    IOPRIO_NR_LEVELS_ = 8,
    IOPRIO_WHO_PROCESS_ = 1,
    IOPRIO_WHO_USER_ = 3,
};

// struct sched_attr as of SCHED_ATTR_SIZE_VER1, the kernel's own size.
typedef struct {
    uint32_t size;
    uint32_t sched_policy;
    uint64_t sched_flags;
    int32_t sched_nice;
    uint32_t sched_priority;
    uint64_t sched_runtime, sched_deadline, sched_period;
    uint32_t sched_util_min, sched_util_max;
} LinuxSchedAttr;
_Static_assert(sizeof(LinuxSchedAttr) == 56, "struct sched_attr");

static KernelProcessTable *table_of(KernelTask *task) { return kernel_process_table(task->process); }

// ---- CPU affinity --------------------------------------------------------------------------------
//
// The guest is shown kernel_online_cpus() CPUs, at most 64, so a mask is one 64-bit word: Linux's
// cpumask_size() for nr_cpu_ids <= 64.

static uint64_t online_cpus_mask(void) {
    int cpus = kernel_online_cpus();
    return cpus >= 64 ? UINT64_MAX : (UINT64_C(1) << cpus) - 1;
}

// The scheduling of thread `pid` (0: the caller), as a guest without a process table (no instance)
// sees every thread: the defaults.
static int sched_of(KernelTask *task, int32_t pid, KernelPidSched *out) {
    memset(out, 0, sizeof(*out));
    if (pid < 0) return -LINUX_ESRCH;
    KernelProcessTable *table = table_of(task);
    return table ? kernel_ptable_get_sched(table, task->tid, pid, out) : 0;
}

static int set_sched(KernelTask *task, int32_t pid, const KernelPidSched *want, unsigned fields) {
    KernelProcessTable *table = table_of(task);
    return table ? kernel_ptable_set_sched(table, task->tid, kernel_task_cred(task), pid, want, fields) : 0;
}

// The online CPUs of thread `pid`'s cpuset (core/fs/cgroup.h): all of them without a cpuset.
static uint64_t cpuset_of(KernelTask *task, int32_t pid) {
    KernelProcessTable *table = table_of(task);
    int32_t tid = !pid ? task->tid : table ? kernel_ptable_pid_resolve(table, task->tid, pid) : 0;
    uint64_t allowed = table && tid > 0 ? kernel_cgroup_cpus_allowed(task->process->instance, tid) : UINT64_MAX;
    allowed &= online_cpus_mask();
    return allowed ? allowed : online_cpus_mask();
}

// The CPUs a thread runs on: those it asked for within those of its cpuset, or all of its cpuset's
// when the two do not meet (Linux's cpuset fallback). KernelPidSched.cpus keeps the mask as asked.
static uint64_t cpus_of(const KernelPidSched *sched, uint64_t cpuset) {
    uint64_t asked = sched->cpus ? sched->cpus & online_cpus_mask() : online_cpus_mask();
    return asked & cpuset ? asked & cpuset : cpuset;
}

// sched_getaffinity (pid, len, mask): the mask's size in bytes.
int64_t kernel_sched_getaffinity(KernelTask *task, const uint64_t args[6]) {
    size_t len = (size_t)args[1];
    if (len < sizeof(uint64_t) || len % sizeof(uint64_t)) return -LINUX_EINVAL;
    KernelPidSched sched;
    int error = sched_of(task, (int32_t)args[0], &sched);
    if (error) return error;
    uint64_t mask = cpus_of(&sched, cpuset_of(task, (int32_t)args[0]));
    if (guest_copy_out(task->process->memory, args[2], &mask, sizeof(mask))) return -LINUX_EFAULT;
    return (int64_t)sizeof(uint64_t);
}

// sched_setaffinity (pid, len, mask): Linux's get_user_cpu_mask reads at most one mask, and a
// shorter one as if the rest were zero; the CPUs the guest is not shown are dropped, and a mask
// left empty, or that meets none of the thread's cpuset's CPUs, is EINVAL once the task is found and
// the caller may change it.
int64_t kernel_sched_setaffinity(KernelTask *task, const uint64_t args[6]) {
    KernelPidSched want = {0};
    size_t len = (size_t)args[1] < sizeof(want.cpus) ? (size_t)args[1] : sizeof(want.cpus);
    if (guest_copy_in(task->process->memory, args[2], &want.cpus, len)) return -LINUX_EFAULT;
    want.cpus &= online_cpus_mask();
    int32_t pid = (int32_t)args[0];
    KernelPidSched now;
    int error = sched_of(task, pid, &now);
    if (error) return error;
    if (!(want.cpus & cpuset_of(task, pid))) {
        // EPERM comes first: try the change with the mask unchanged.
        want.cpus = now.cpus;
        error = set_sched(task, pid, &want, KERNEL_SCHED_SET_CPUS);
        return error ? error : -LINUX_EINVAL;
    }
    if (want.cpus == online_cpus_mask()) want.cpus = 0;
    return set_sched(task, pid, &want, KERNEL_SCHED_SET_CPUS);
}

// getcpu (cpu, node, cache): the first CPU the thread may run on, of node 0. The guest's threads
// are not tied to a CPU it could name, and callers (the JVM, allocators with per-CPU caches) want a
// valid id, one sched_setaffinity allows.
int64_t kernel_getcpu(KernelTask *task, const uint64_t args[6]) {
    KernelPidSched sched;
    sched_of(task, 0, &sched);
    uint32_t ids[2] = {(uint32_t)__builtin_ctzll(cpus_of(&sched, cpuset_of(task, 0))), 0};
    for (int i = 0; i < 2; ++i)
        if (args[i] && guest_copy_out(task->process->memory, args[i], &ids[i], sizeof(ids[i]))) return -LINUX_EFAULT;
    return 0;
}

// ---- Policy and priority -------------------------------------------------------------------------

static int real_time(uint32_t policy) { return policy == KERNEL_SCHED_FIFO || policy == KERNEL_SCHED_RR; }
static int fair(uint32_t policy) { return policy == KERNEL_SCHED_OTHER || policy == KERNEL_SCHED_BATCH; }
static int valid_policy(uint32_t policy) {
    return fair(policy) || real_time(policy) || policy == KERNEL_SCHED_IDLE || policy == SCHED_DEADLINE_;
}

// SCHED_DEADLINE's parameters as Linux's __checkparam_dl takes them (the sysctl bounds on the
// period aside).
static int deadline_valid(const LinuxSchedAttr *attr) {
    uint64_t period = attr->sched_period ? attr->sched_period : attr->sched_deadline;
    return attr->sched_deadline && attr->sched_runtime >= 1024 && !(attr->sched_deadline >> 63) &&
           !(attr->sched_period >> 63) && period >= attr->sched_deadline && attr->sched_deadline >= attr->sched_runtime;
}

// Linux's __sched_setscheduler for thread `pid`, whose scheduling is `now`: `attr` with its policy
// already resolved (KEEP_POLICY, sched_setparam). What a real-time thread does not use stays.
static int64_t setscheduler(KernelTask *task, int32_t pid, const KernelPidSched *now, const LinuxSchedAttr *attr) {
    uint32_t policy = attr->sched_policy;
    if (!valid_policy(policy) || (attr->sched_flags & ~(uint64_t)SCHED_FLAG_ALL_)) return -LINUX_EINVAL;
    if (attr->sched_priority > MAX_RT_PRIO_ - 1) return -LINUX_EINVAL;
    if ((policy == SCHED_DEADLINE_ && !deadline_valid(attr)) || real_time(policy) != (attr->sched_priority != 0))
        return -LINUX_EINVAL;
    // Utilization clamps are a kernel without CONFIG_UCLAMP_TASK's.
    if (attr->sched_flags & SCHED_FLAG_UTIL_CLAMP_) return -LINUX_EOPNOTSUPP;
    if (policy == SCHED_DEADLINE_) {
        // Not modelled: a deadline task needs the kernel's admission control. An unprivileged
        // caller gets Linux's EPERM; a privileged one what Linux says when the bandwidth is taken.
        const KernelCredentials *cred = kernel_task_cred(task);
        return kernel_cred_capable(cred, KERNEL_CAP_SYS_NICE) ? -LINUX_EBUSY : -LINUX_EPERM;
    }
    KernelPidSched want = *now;
    unsigned fields = KERNEL_SCHED_SET_POLICY;
    want.policy = (uint8_t)policy;
    want.priority = (uint8_t)attr->sched_priority;
    want.reset_on_fork = !!(attr->sched_flags & SCHED_FLAG_RESET_ON_FORK_);
    if (fair(policy) && !(attr->sched_flags & SCHED_FLAG_KEEP_PARAMS_)) {
        int nice = attr->sched_nice < -20 ? -20 : (attr->sched_nice > 19 ? 19 : attr->sched_nice);
        want.nice = (int8_t)nice;
        fields |= KERNEL_SCHED_SET_NICE;
    }
    if (attr->sched_flags & SCHED_FLAG_KEEP_PARAMS_) want.priority = now->priority;
    return set_sched(task, pid, &want, fields);
}

int64_t kernel_sched_getscheduler(KernelTask *task, int32_t pid) {
    if (pid < 0) return -LINUX_EINVAL;
    KernelPidSched sched;
    int error = sched_of(task, pid, &sched);
    if (error) return error;
    return sched.policy | (sched.reset_on_fork ? SCHED_RESET_ON_FORK_ : 0);
}

int64_t kernel_sched_getparam(KernelTask *task, int32_t pid, uint64_t param) {
    if (!param || pid < 0) return -LINUX_EINVAL;
    KernelPidSched sched;
    int error = sched_of(task, pid, &sched);
    if (error) return error;
    int32_t priority = real_time(sched.policy) ? sched.priority : 0;
    return guest_copy_out(task->process->memory, param, &priority, sizeof(priority)) ? -LINUX_EFAULT : 0;
}

int64_t kernel_sched_setscheduler(KernelTask *task, int32_t pid, int32_t policy, uint64_t param, int keep_policy) {
    if (!param || pid < 0) return -LINUX_EINVAL;
    int32_t priority;
    if (guest_copy_in(task->process->memory, param, &priority, sizeof(priority))) return -LINUX_EFAULT;
    KernelPidSched now;
    int error = sched_of(task, pid, &now);
    if (error) return error;
    LinuxSchedAttr attr = {.sched_priority = (uint32_t)priority, .sched_nice = now.nice};
    if (keep_policy) {
        attr.sched_policy = now.policy;
        attr.sched_flags = now.reset_on_fork ? SCHED_FLAG_RESET_ON_FORK_ : 0;
    } else {
        if (policy < 0) return -LINUX_EINVAL;
        if (policy & SCHED_RESET_ON_FORK_) attr.sched_flags |= SCHED_FLAG_RESET_ON_FORK_;
        attr.sched_policy = (uint32_t)policy & ~(uint32_t)SCHED_RESET_ON_FORK_;
    }
    return setscheduler(task, pid, &now, &attr);
}

// sched_setattr (pid, attr, flags). Linux's sched_copy_attr: a size of 0 is the first one; one the
// kernel does not know is E2BIG, with the kernel's own size written back, unless what the kernel
// does not know of it is zero.
int64_t kernel_sched_setattr(KernelTask *task, const uint64_t args[6]) {
    int32_t pid = (int32_t)args[0];
    uint64_t address = args[1];
    if (!address || pid < 0 || args[2]) return -LINUX_EINVAL;
    const GuestMemory *memory = task->process->memory;
    uint32_t size;
    if (guest_copy_in(memory, address, &size, sizeof(size))) return -LINUX_EFAULT;
    if (!size) size = SCHED_ATTR_SIZE_VER0_;
    LinuxSchedAttr attr;
    int copied = size < SCHED_ATTR_SIZE_VER0_ || size > memory->page_size
                     ? -LINUX_E2BIG : guest_copy_struct_in(memory, address, size, &attr, sizeof(attr));
    if (copied == -LINUX_E2BIG) {
        uint32_t ours = sizeof(LinuxSchedAttr);
        return guest_copy_out(memory, address, &ours, sizeof(ours)) ? -LINUX_EFAULT : -LINUX_E2BIG;
    }
    if (copied) return copied;
    if ((int32_t)attr.sched_policy < 0) return -LINUX_EINVAL;
    KernelPidSched now;
    int error = sched_of(task, pid, &now);
    if (error) return error;
    if (attr.sched_flags & SCHED_FLAG_KEEP_POLICY_) attr.sched_policy = now.policy;
    return setscheduler(task, pid, &now, &attr);
}

// sched_getattr (pid, attr, size, flags): the kernel's struct, cut to `size`, which it says.
int64_t kernel_sched_getattr(KernelTask *task, const uint64_t args[6]) {
    int32_t pid = (int32_t)args[0];
    uint64_t size = args[2];
    if (!args[1] || pid < 0 || size > 4096 || size < SCHED_ATTR_SIZE_VER0_ || args[3]) return -LINUX_EINVAL;
    KernelPidSched sched;
    int error = sched_of(task, pid, &sched);
    if (error) return error;
    LinuxSchedAttr attr = {
        .size = (uint32_t)(size < sizeof(attr) ? size : sizeof(attr)),
        .sched_policy = sched.policy,
        .sched_flags = sched.reset_on_fork ? SCHED_FLAG_RESET_ON_FORK_ : 0,
    };
    if (real_time(sched.policy)) attr.sched_priority = sched.priority;
    else attr.sched_nice = sched.nice;
    return guest_copy_out(task->process->memory, args[1], &attr, attr.size) ? -LINUX_EFAULT : 0;
}

// ---- I/O priority ---------------------------------------------------------------------------------

// Linux's ioprio_check_cap.
static int ioprio_valid(KernelTask *task, uint32_t ioprio) {
    uint32_t class = (ioprio >> 13) & 7, level = ioprio & 7;
    switch (class) {
    case IOPRIO_CLASS_RT_: {
        const KernelCredentials *cred = kernel_task_cred(task);
        if (!kernel_cred_capable(cred, KERNEL_CAP_SYS_NICE) && !kernel_cred_capable(cred, KERNEL_CAP_SYS_ADMIN))
            return -LINUX_EPERM;
    }
        // fall through
    case IOPRIO_CLASS_BE_: return level >= IOPRIO_NR_LEVELS_ ? -LINUX_EINVAL : 0;
    case IOPRIO_CLASS_IDLE_: return 0;
    case IOPRIO_CLASS_NONE_: return level ? -LINUX_EINVAL : 0;
    default: return -LINUX_EINVAL;
    }
}

// ioprio_set (which, who, ioprio) and ioprio_get (which, who): IOPRIO_WHO_PROCESS (a thread),
// IOPRIO_WHO_PGRP or IOPRIO_WHO_USER, whom the table finds as for setpriority.
static int64_t ioprio_call(KernelTask *task, const uint64_t args[6], int set) {
    int which = (int)(int32_t)args[0];
    if (which < IOPRIO_WHO_PROCESS_ || which > IOPRIO_WHO_USER_) return -LINUX_EINVAL;
    KernelProcessTable *table = table_of(task);
    if (!table) return set < 0 ? IOPRIO_CLASS_NONE_ : 0;
    return kernel_ptable_ioprio(table, task->tid, kernel_task_cred(task), which - IOPRIO_WHO_PROCESS_,
                                (int32_t)args[1], set);
}

int64_t kernel_ioprio_set(KernelTask *task, const uint64_t args[6]) {
    uint32_t ioprio = (uint32_t)args[2];
    if (ioprio > 0xffff) return -LINUX_EINVAL;
    int error = ioprio_valid(task, ioprio);
    return error ? error : ioprio_call(task, args, (int)ioprio);
}

int64_t kernel_ioprio_get(KernelTask *task, const uint64_t args[6]) { return ioprio_call(task, args, -1); }

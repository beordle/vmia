// The credential system calls (sys_cred.h).

#include "core/task/sys_cred.h"
#include "core/errno_map.h"
#include "core/task/sys_process.h"

#include <string.h>

// ---- Where credentials live -----------------------------------------------------------------------

// The identity is set before the first system call and never changes after (a fork child or a
// restore sets it before its threads run).
const KernelCredentials *kernel_task_cred(const KernelTask *task) {
    return task && task->has_cred ? &task->cred : kernel_cred_initial();
}

const KernelCredentials *kernel_cred_current(void) { return kernel_task_cred(kernel_current); }

uint32_t guest_effective_uid(void) { return kernel_cred_current()->euid; }
uint32_t guest_effective_gid(void) { return kernel_cred_current()->egid; }

void kernel_cred_commit(KernelTask *task, const KernelCredentials *cred) {
    task->cred = *cred;
    task->has_cred = 1;
    KernelProcessTable *table = kernel_process_table(task->process);
    if (table && task->tid > 0) kernel_ptable_set_cred(table, task->tid, cred);
}

void kernel_cred_start(KernelTask *task) {
    KernelProcessTable *table = kernel_process_table(task->process);
    if (table) kernel_ptable_set_identity(table, kernel_identity());
    kernel_cred_commit(task, kernel_cred_initial());
}

void kernel_cred_adopt(KernelTask *task) {
    KernelProcessTable *table = kernel_process_table(task->process);
    if (!table) return;
    KernelIdentity identity;
    kernel_ptable_identity(table, &identity);
    kernel_identity_configure(&identity);
    KernelPidRecord record;
    if (task->tid > 0 && !kernel_ptable_get(table, task->tid, &record)) {
        task->cred = record.cred;
        task->has_cred = 1;
    }
}

void kernel_cred_on_exec(KernelTask *task, const KernelStat *file) {
    KernelCredentials cred = *kernel_task_cred(task);
    int secure = 0;
    kernel_cred_exec(&cred, file, 0, &secure);
    task->secure_exec = secure;
    kernel_cred_commit(task, &cred);
}

// ---- Ids ------------------------------------------------------------------------------------------

// A transition of the caller's credentials: `change` computes it on a copy, which is stored when
// it succeeds.
#define CHANGE(task, call)                                                       \
    do {                                                                         \
        KernelCredentials cred = *kernel_task_cred(task);                        \
        int error = call;                                                        \
        if (!error) kernel_cred_commit(task, &cred);                             \
        return error;                                                            \
    } while (0)

int64_t kernel_sys_getid(KernelTask *task, int which) {
    const KernelCredentials *cred = kernel_task_cred(task);
    switch (which) {
    case KERNEL_GETUID: return cred->uid;
    case KERNEL_GETEUID: return cred->euid;
    case KERNEL_GETGID: return cred->gid;
    default: return cred->egid;
    }
}

int64_t kernel_sys_setuid(KernelTask *task, uint64_t uid) { CHANGE(task, kernel_cred_setuid(&cred, (uint32_t)uid)); }
int64_t kernel_sys_setgid(KernelTask *task, uint64_t gid) { CHANGE(task, kernel_cred_setgid(&cred, (uint32_t)gid)); }

int64_t kernel_sys_setreuid(KernelTask *task, uint64_t ruid, uint64_t euid) {
    CHANGE(task, kernel_cred_setreuid(&cred, (uint32_t)ruid, (uint32_t)euid));
}

int64_t kernel_sys_setregid(KernelTask *task, uint64_t rgid, uint64_t egid) {
    CHANGE(task, kernel_cred_setregid(&cred, (uint32_t)rgid, (uint32_t)egid));
}

int64_t kernel_sys_setresuid(KernelTask *task, uint64_t ruid, uint64_t euid, uint64_t suid) {
    CHANGE(task, kernel_cred_setresuid(&cred, (uint32_t)ruid, (uint32_t)euid, (uint32_t)suid));
}

int64_t kernel_sys_setresgid(KernelTask *task, uint64_t rgid, uint64_t egid, uint64_t sgid) {
    CHANGE(task, kernel_cred_setresgid(&cred, (uint32_t)rgid, (uint32_t)egid, (uint32_t)sgid));
}

static int64_t put_ids(const KernelTask *task, const uint64_t addresses[3], const uint32_t ids[3]) {
    for (int index = 0; index < 3; ++index)
        if (guest_copy_out(task->process->memory, addresses[index], &ids[index], sizeof(ids[index])))
            return -LINUX_EFAULT;
    return 0;
}

int64_t kernel_sys_getresuid(KernelTask *task, uint64_t ruid, uint64_t euid, uint64_t suid) {
    const KernelCredentials *cred = kernel_task_cred(task);
    return put_ids(task, (const uint64_t[3]){ruid, euid, suid}, (const uint32_t[3]){cred->uid, cred->euid, cred->suid});
}

int64_t kernel_sys_getresgid(KernelTask *task, uint64_t rgid, uint64_t egid, uint64_t sgid) {
    const KernelCredentials *cred = kernel_task_cred(task);
    return put_ids(task, (const uint64_t[3]){rgid, egid, sgid}, (const uint32_t[3]){cred->gid, cred->egid, cred->sgid});
}

int64_t kernel_sys_setfsuid(KernelTask *task, uint64_t fsuid) {
    KernelCredentials cred = *kernel_task_cred(task);
    uint32_t old = kernel_cred_setfsuid(&cred, (uint32_t)fsuid);
    if (memcmp(&cred, kernel_task_cred(task), sizeof(cred))) kernel_cred_commit(task, &cred);
    return old;
}

int64_t kernel_sys_setfsgid(KernelTask *task, uint64_t fsgid) {
    KernelCredentials cred = *kernel_task_cred(task);
    uint32_t old = kernel_cred_setfsgid(&cred, (uint32_t)fsgid);
    if (memcmp(&cred, kernel_task_cred(task), sizeof(cred))) kernel_cred_commit(task, &cred);
    return old;
}

int64_t kernel_sys_getgroups(KernelTask *task, uint64_t size, uint64_t list) {
    const KernelCredentials *cred = kernel_task_cred(task);
    if ((int32_t)size < 0) return -LINUX_EINVAL;
    if (!size) return cred->ngroups;
    if ((uint32_t)size < cred->ngroups) return -LINUX_EINVAL;
    if (cred->ngroups && guest_copy_out(task->process->memory, list, cred->groups, cred->ngroups * sizeof(uint32_t)))
        return -LINUX_EFAULT;
    return cred->ngroups;
}

int64_t kernel_sys_setgroups(KernelTask *task, uint64_t size, uint64_t list) {
    if ((int32_t)size < 0 || (uint32_t)size > 65536) return -LINUX_EINVAL; // NGROUPS_MAX
    uint32_t groups[KERNEL_CRED_GROUPS];
    if (size > KERNEL_CRED_GROUPS) {
        // Linux checks permission first; then this kernel's bound.
        return kernel_cred_capable(kernel_task_cred(task), KERNEL_CAP_SETGID) ? -LINUX_EINVAL : -LINUX_EPERM;
    }
    if (size && guest_copy_in(task->process->memory, list, groups, (size_t)size * sizeof(uint32_t)))
        return -LINUX_EFAULT;
    CHANGE(task, kernel_cred_setgroups(&cred, groups, (size_t)size));
}

// ---- Capabilities ---------------------------------------------------------------------------------

enum {
    CAP_VERSION_1 = 0x19980330,
    CAP_VERSION_2 = 0x20071026,
    CAP_VERSION_3 = 0x20080522,
};

typedef struct {
    uint32_t version;
    int32_t pid;
} CapHeader;

typedef struct {
    uint32_t effective, permitted, inheritable;
} CapData;

// The header's version: how many CapData follow (1 or 2). An unknown one is replaced by version
// 3 in the guest's header and is -EINVAL, as Linux's cap_validate_magic.
static int cap_words(KernelTask *task, uint64_t address, CapHeader *header) {
    if (guest_copy_in(task->process->memory, address, header, sizeof(*header))) return -LINUX_EFAULT;
    if (header->version == CAP_VERSION_1) return 1;
    if (header->version == CAP_VERSION_2 || header->version == CAP_VERSION_3) return 2;
    uint32_t version = CAP_VERSION_3;
    if (guest_copy_out(task->process->memory, address, &version, sizeof(version))) return -LINUX_EFAULT;
    return -LINUX_EINVAL;
}

int64_t kernel_sys_capget(KernelTask *task, uint64_t header_address, uint64_t data) {
    CapHeader header;
    int words = cap_words(task, header_address, &header);
    if (words < 0 || !data) return !data && words == -LINUX_EINVAL ? 0 : words;
    if (header.pid < 0) return -LINUX_EINVAL;
    KernelCredentials cred = *kernel_task_cred(task);
    if (header.pid && header.pid != task->tid) {
        KernelProcessTable *table = kernel_process_table(task->process);
        KernelPidRecord record;
        if (!table || kernel_ptable_get(table, header.pid, &record) || record.state == KERNEL_PID_ZOMBIE)
            return -LINUX_ESRCH;
        cred = record.cred;
    }
    CapData out[2];
    for (int index = 0; index < 2; ++index)
        out[index] = (CapData){(uint32_t)(cred.cap_effective >> (32 * index)),
                               (uint32_t)(cred.cap_permitted >> (32 * index)),
                               (uint32_t)(cred.cap_inheritable >> (32 * index))};
    return guest_copy_out(task->process->memory, data, out, (size_t)words * sizeof(CapData)) ? -LINUX_EFAULT : 0;
}

int64_t kernel_sys_capset(KernelTask *task, uint64_t header_address, uint64_t data) {
    CapHeader header;
    int words = cap_words(task, header_address, &header);
    if (words < 0) return words;
    if (header.pid && header.pid != task->tid) return -LINUX_EPERM;
    CapData in[2] = {{0}};
    if (guest_copy_in(task->process->memory, data, in, (size_t)words * sizeof(CapData))) return -LINUX_EFAULT;
    uint64_t effective = in[0].effective | (uint64_t)in[1].effective << 32;
    uint64_t permitted = in[0].permitted | (uint64_t)in[1].permitted << 32;
    uint64_t inheritable = in[0].inheritable | (uint64_t)in[1].inheritable << 32;
    CHANGE(task, kernel_cred_capset(&cred, effective, permitted, inheritable));
}

int64_t kernel_sys_prctl_cred(KernelTask *task, const uint64_t args[6]) {
    KernelCredentials cred = *kernel_task_cred(task);
    int changed = 0;
    int64_t result = kernel_cred_prctl(&cred, (int)(uint32_t)args[0], args, &changed);
    if (changed) kernel_cred_commit(task, &cred);
    return result;
}

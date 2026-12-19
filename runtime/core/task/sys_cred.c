// The credential system calls (sys_cred.h).

#include "core/task/sys_cred.h"
#include "core/linux_errno.h"
#include "core/task/sys_process.h"
#include "core/task/sys_task.h"
#include "core/instance/instance.h"
#include "core/task/vfork.h"

#include <stdlib.h>
#include <string.h>

// ---- Where credentials live -----------------------------------------------------------------------

// The identity is set before the first system call and never changes after (a fork child or a
// restore sets it before its threads run).
const KernelCredentials *kernel_task_cred(const KernelTask *task) {
    if (task && task->darwin.has_thread_ids) return &task->darwin.thread_cred;
    return task && task->has_cred ? &task->cred : kernel_cred_initial();
}

const KernelCredentials *kernel_cred_current(void) { return kernel_task_cred(kernel_current); }

uint32_t guest_effective_uid(void) { return kernel_cred_current()->euid; }
uint32_t guest_effective_gid(void) { return kernel_cred_current()->egid; }

KernelProcessTable *kernel_cred_table(const KernelProcess *process) {
    return kernel_process_table(process);
}

int64_t kernel_sys_unshare(KernelTask *task, uint64_t flags) {
    if (!flags) return 0;
    if (flags == KERNEL_CLONE_NEWNS || flags == (KERNEL_CLONE_NEWNS | KERNEL_CLONE_FS)) {
        const KernelCredentials *cred = kernel_task_cred(task);
        if (!kernel_cred_capable(cred, KERNEL_CAP_SYS_ADMIN)) return -LINUX_EPERM;
        KernelFiles *files = kernel_task_files(task);
        if (!files || kernel_vfork_active(task->process)) return -LINUX_EOPNOTSUPP;
        KernelFiles copy = {0};
        int error = kernel_files_inherit(files, &copy, files->table, 0);
        if (!error) error = kernel_mount_space_clone(&copy, task->process->instance);
        if (error) {
            kernel_files_release(&copy);
            return error;
        }
        kernel_files_release(&task->private_files);
        task->private_files = copy;
        task->files_owner = task->process;
        kernel_task_publish_mountns(task);
        return 0;
    }
    KernelProcessTable *table = kernel_process_table(task->process);
    if (flags != KERNEL_CLONE_NEWUSER || !table || task->tid != task->process->pid) return -LINUX_EINVAL;
    KernelCredentials cred;
    int error = kernel_ptable_new_user_namespace(table, task->tid, &cred);
    if (!error) task->cred = cred, task->has_cred = 1;
    return error;
}

static uint32_t translate_id(const KernelTask *task, KernelIdType type, uint32_t value, int to_guest) {
    KernelUserNamespaceId ns = kernel_task_cred(task)->user_namespace;
    if (!ns || value == UINT32_MAX) return value;
    KernelProcessTable *table = kernel_process_table(task->process);
    if (!table) return UINT32_MAX;
    kernel_ptable_lock_word(table, &table->records->lock);
    const KernelUserNamespaces *store = &table->records->user_namespaces;
    uint32_t id = to_guest ? kernel_userns_from_canonical(store, ns, type, value)
                           : kernel_userns_to_canonical(store, ns, type, value);
    kernel_ptable_unlock_word(&table->records->lock);
    return id;
}

uint32_t kernel_cred_guest_id(const KernelTask *task, KernelIdType type, uint32_t canonical) {
    uint32_t id = translate_id(task, type, canonical, 1);
    return id == UINT32_MAX && kernel_task_cred(task)->user_namespace ? KERNEL_OVERFLOW_ID : id;
}

uint32_t kernel_cred_canonical_id(const KernelTask *task, KernelIdType type, uint32_t id) {
    return translate_id(task, type, id, 0);
}

int kernel_cred_darwin_system_info(const KernelTask *task, const char *type) {
    if (!task || !task->process) return 0;
    return kernel_ptable_darwin_sandbox_info(kernel_cred_table(task->process), task->process->pid, type);
}

void kernel_cred_commit(KernelTask *task, const KernelCredentials *cred) {
    KernelProcessTable *table = kernel_process_table(task->process);
    if (table && task->tid > 0) kernel_ptable_set_cred(table, task->tid, cred);
    task->cred = *cred;
    task->has_cred = 1;
}

void kernel_cred_begin(KernelTask *task, const KernelCredentials *cred) {
    kernel_cred_commit(task, cred);
    // Not a change of identity (which kernel_ptable_set_cred takes it for, coming from the record's
    // root): its program is as one a launcher with these credentials ran, dumpable unless they are
    // set-ID ones, as Linux's begin_new_exec makes it.
    KernelProcessTable *table = kernel_process_table(task->process);
    if (table && task->process->pid > 0)
        kernel_ptable_dumpable(table, task->process->pid, cred->euid == cred->uid && cred->egid == cred->gid);
}

void kernel_cred_start(KernelTask *task) {
    KernelProcessTable *table = kernel_process_table(task->process);
    if (table) kernel_ptable_set_identity(table, kernel_identity());
    kernel_cred_begin(task, kernel_cred_initial());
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

// The program's stat as `task`'s user namespace sees it: a set-ID bit whose id it does not map
// does not count.
static const KernelStat *exec_view(KernelTask *task, const KernelStat *file, KernelStat *status) {
    if (!file || !kernel_task_cred(task)->user_namespace) return file;
    *status = *file;
    if (translate_id(task, KERNEL_UID_MAP, status->uid, 1) == UINT32_MAX) status->mode &= ~04000u;
    if (translate_id(task, KERNEL_GID_MAP, status->gid, 1) == UINT32_MAX) status->mode &= ~02000u;
    return status;
}

int kernel_cred_exec_check(KernelTask *task, const KernelStat *file, int nosuid, const KernelFileCaps *caps) {
    KernelCredentials cred = *kernel_task_cred(task);
    KernelStat status;
    int secure = 0;
    return kernel_cred_exec(&cred, exec_view(task, file, &status), caps, kernel_cred_canonical_id(task, KERNEL_UID_MAP, 0),
                            nosuid, &secure);
}

void kernel_cred_on_exec(KernelTask *task, const KernelStat *file, int nosuid, const KernelFileCaps *caps) {
    KernelCredentials cred = *kernel_task_cred(task);
    int secure = 0;
    KernelStat status;
    // kernel_cred_exec_check said yes; should it not now, the file runs without its capabilities.
    if (kernel_cred_exec(&cred, exec_view(task, file, &status), caps, kernel_cred_canonical_id(task, KERNEL_UID_MAP, 0),
                         nosuid, &secure))
        (void)kernel_cred_exec(&cred, exec_view(task, file, &status), NULL,
                               kernel_cred_canonical_id(task, KERNEL_UID_MAP, 0), nosuid, &secure);
    task->secure_exec = secure;
    kernel_cred_commit(task, &cred);
}

// ---- File capabilities (security.capability) -------------------------------------------------------

// rootid_owns_currentns, for `task`.
static int root_owns(const KernelTask *task, uint32_t rootid) {
    KernelUserNamespaceId ns = kernel_task_cred(task)->user_namespace;
    if (!ns) return rootid == 0;
    KernelProcessTable *table = kernel_process_table(task->process);
    if (!table) return 0;
    kernel_ptable_lock_word(table, &table->records->lock);
    int owns = kernel_userns_root_owns(&table->records->user_namespaces, ns, rootid);
    kernel_ptable_unlock_word(&table->records->lock);
    return owns;
}

int kernel_cred_file_caps(KernelTask *task, const void *value, size_t size, KernelFileCaps *out) {
    int error = kernel_file_caps_decode(value, size, out);
    if (error) return error;
    return root_owns(task, out->rootid);
}

// capable_wrt_inode_uidgid(CAP_SETFCAP): the capability in the caller's user namespace, and the
// file's owner and group mapped there.
static int may_set_caps(KernelTask *task, const KernelStat *file) {
    if (!kernel_cred_effective_cap(kernel_task_cred(task), KERNEL_CAP_SETFCAP)) return 0;
    return translate_id(task, KERNEL_UID_MAP, file->uid, 1) != UINT32_MAX &&
           translate_id(task, KERNEL_GID_MAP, file->gid, 1) != UINT32_MAX;
}

int kernel_cred_file_caps_set(KernelTask *task, const KernelStat *file, unsigned char *value, size_t *size) {
    if (!kernel_file_caps_settable(value, *size)) return -LINUX_EINVAL;
    if (!may_set_caps(task, file)) return -LINUX_EPERM;
    // The initial user namespace's root writes revision 2 as it is.
    if (*size == KERNEL_FILE_CAPS_SIZE_2 && !kernel_task_cred(task)->user_namespace) return 0;
    KernelFileCaps caps;
    if (kernel_file_caps_decode(value, *size, &caps)) return -LINUX_EINVAL;
    // The rootid the caller names (0 for revision 2) is its namespace's: the file keeps it canonical.
    uint32_t rootid = kernel_cred_canonical_id(task, KERNEL_UID_MAP, caps.rootid);
    if (rootid == UINT32_MAX) return -LINUX_EINVAL;
    caps.revision = KERNEL_VFS_CAP_REVISION_3;
    caps.rootid = rootid;
    *size = kernel_file_caps_encode(&caps, value);
    return 0;
}

int kernel_cred_file_caps_remove(KernelTask *task, const KernelStat *file) {
    return may_set_caps(task, file) ? 0 : -LINUX_EPERM;
}

int64_t kernel_cred_file_caps_get(KernelTask *task, unsigned char *value, size_t size) {
    KernelFileCaps caps;
    if (kernel_file_caps_decode(value, size, &caps) || caps.revision == KERNEL_VFS_CAP_REVISION_1)
        return -LINUX_EINVAL;
    // A root the reader maps, other than its own root, is shown as revision 3 with that uid.
    uint32_t mapped = translate_id(task, KERNEL_UID_MAP, caps.rootid, 1);
    if (mapped != UINT32_MAX && mapped != 0) {
        caps.revision = KERNEL_VFS_CAP_REVISION_3;
        caps.rootid = mapped;
        return (int64_t)kernel_file_caps_encode(&caps, value);
    }
    if (!root_owns(task, caps.rootid)) return -LINUX_EOVERFLOW;
    caps.revision = KERNEL_VFS_CAP_REVISION_2;
    caps.rootid = 0;
    return (int64_t)kernel_file_caps_encode(&caps, value);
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
    case KERNEL_GETUID: return kernel_cred_guest_id(task, KERNEL_UID_MAP, cred->uid);
    case KERNEL_GETEUID: return kernel_cred_guest_id(task, KERNEL_UID_MAP, cred->euid);
    case KERNEL_GETGID: return kernel_cred_guest_id(task, KERNEL_GID_MAP, cred->gid);
    default: return kernel_cred_guest_id(task, KERNEL_GID_MAP, cred->egid);
    }
}

static int map_ids(const KernelTask *task, KernelIdType type, uint32_t *ids, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        if (ids[i] == UINT32_MAX) continue; // leave the ID as it is
        ids[i] = kernel_cred_canonical_id(task, type, ids[i]);
        if (ids[i] == UINT32_MAX) return -LINUX_EINVAL;
    }
    return 0;
}

int64_t kernel_sys_setuid(KernelTask *task, uint64_t uid) {
    uint32_t id = (uint32_t)uid;
    if (map_ids(task, KERNEL_UID_MAP, &id, 1)) return -LINUX_EINVAL;
    CHANGE(task, kernel_cred_setuid(&cred, id, kernel_cred_canonical_id(task, KERNEL_UID_MAP, 0)));
}

int64_t kernel_sys_setgid(KernelTask *task, uint64_t gid) {
    uint32_t id = (uint32_t)gid;
    if (map_ids(task, KERNEL_GID_MAP, &id, 1)) return -LINUX_EINVAL;
    CHANGE(task, kernel_cred_setgid(&cred, id));
}

int64_t kernel_sys_setreuid(KernelTask *task, uint64_t ruid, uint64_t euid) {
    uint32_t ids[] = {(uint32_t)ruid, (uint32_t)euid};
    if (map_ids(task, KERNEL_UID_MAP, ids, 2)) return -LINUX_EINVAL;
    CHANGE(task, kernel_cred_setreuid(&cred, ids[0], ids[1], kernel_cred_canonical_id(task, KERNEL_UID_MAP, 0)));
}

int64_t kernel_sys_setregid(KernelTask *task, uint64_t rgid, uint64_t egid) {
    uint32_t ids[] = {(uint32_t)rgid, (uint32_t)egid};
    if (map_ids(task, KERNEL_GID_MAP, ids, 2)) return -LINUX_EINVAL;
    CHANGE(task, kernel_cred_setregid(&cred, ids[0], ids[1]));
}

int64_t kernel_sys_setresuid(KernelTask *task, uint64_t ruid, uint64_t euid, uint64_t suid) {
    uint32_t ids[] = {(uint32_t)ruid, (uint32_t)euid, (uint32_t)suid};
    if (map_ids(task, KERNEL_UID_MAP, ids, 3)) return -LINUX_EINVAL;
    CHANGE(task, kernel_cred_setresuid(&cred, ids[0], ids[1], ids[2], kernel_cred_canonical_id(task, KERNEL_UID_MAP, 0)));
}

int64_t kernel_sys_setresgid(KernelTask *task, uint64_t rgid, uint64_t egid, uint64_t sgid) {
    uint32_t ids[] = {(uint32_t)rgid, (uint32_t)egid, (uint32_t)sgid};
    if (map_ids(task, KERNEL_GID_MAP, ids, 3)) return -LINUX_EINVAL;
    CHANGE(task, kernel_cred_setresgid(&cred, ids[0], ids[1], ids[2]));
}

static int64_t put_ids(const KernelTask *task, KernelIdType type, const uint64_t addresses[3], const uint32_t ids[3]) {
    for (int index = 0; index < 3; ++index) {
        uint32_t id = kernel_cred_guest_id(task, type, ids[index]);
        if (guest_copy_out(task->process->memory, addresses[index], &id, sizeof(id)))
            return -LINUX_EFAULT;
    }
    return 0;
}

int64_t kernel_sys_getresuid(KernelTask *task, uint64_t ruid, uint64_t euid, uint64_t suid) {
    const KernelCredentials *cred = kernel_task_cred(task);
    return put_ids(task, KERNEL_UID_MAP, (const uint64_t[3]){ruid, euid, suid},
                   (const uint32_t[3]){cred->uid, cred->euid, cred->suid});
}

int64_t kernel_sys_getresgid(KernelTask *task, uint64_t rgid, uint64_t egid, uint64_t sgid) {
    const KernelCredentials *cred = kernel_task_cred(task);
    return put_ids(task, KERNEL_GID_MAP, (const uint64_t[3]){rgid, egid, sgid},
                   (const uint32_t[3]){cred->gid, cred->egid, cred->sgid});
}

int64_t kernel_sys_setfsuid(KernelTask *task, uint64_t fsuid) {
    KernelCredentials cred = *kernel_task_cred(task);
    uint32_t id = kernel_cred_canonical_id(task, KERNEL_UID_MAP, (uint32_t)fsuid);
    uint32_t old = kernel_cred_setfsuid(&cred, id, kernel_cred_canonical_id(task, KERNEL_UID_MAP, 0));
    if (memcmp(&cred, kernel_task_cred(task), sizeof(cred))) kernel_cred_commit(task, &cred);
    return kernel_cred_guest_id(task, KERNEL_UID_MAP, old);
}

int64_t kernel_sys_setfsgid(KernelTask *task, uint64_t fsgid) {
    KernelCredentials cred = *kernel_task_cred(task);
    uint32_t old = kernel_cred_setfsgid(&cred, kernel_cred_canonical_id(task, KERNEL_GID_MAP, (uint32_t)fsgid));
    if (memcmp(&cred, kernel_task_cred(task), sizeof(cred))) kernel_cred_commit(task, &cred);
    return kernel_cred_guest_id(task, KERNEL_GID_MAP, old);
}

int64_t kernel_sys_getgroups(KernelTask *task, uint64_t size, uint64_t list) {
    const uint32_t *groups;
    uint32_t count = kernel_cred_groups(kernel_task_cred(task), &groups);
    if ((int32_t)size < 0) return -LINUX_EINVAL;
    if (!size) return count;
    if ((uint32_t)size < count) return -LINUX_EINVAL;
    // In the guest's ids, a block at a time.
    enum { BLOCK = 256 };
    uint32_t block[BLOCK];
    for (uint32_t done = 0; done < count;) {
        uint32_t step = count - done < BLOCK ? count - done : BLOCK;
        for (uint32_t i = 0; i < step; ++i) block[i] = kernel_cred_guest_id(task, KERNEL_GID_MAP, groups[done + i]);
        if (guest_copy_out(task->process->memory, list + (uint64_t)done * sizeof(uint32_t), block, step * sizeof(uint32_t)))
            return -LINUX_EFAULT;
        done += step;
    }
    return count;
}

int64_t kernel_sys_setgroups(KernelTask *task, uint64_t size, uint64_t list) {
    if ((int32_t)size < 0 || (uint32_t)size > KERNEL_NGROUPS_MAX) return -LINUX_EINVAL;
    const KernelCredentials *current = kernel_task_cred(task);
    if (!kernel_cred_effective_cap(current, KERNEL_CAP_SETGID)) return -LINUX_EPERM;
    KernelProcessTable *table = kernel_process_table(task->process);
    if (current->user_namespace) {
        if (!table) return -LINUX_EPERM;
        kernel_ptable_lock_word(table, &table->records->lock);
        int allowed = kernel_userns_may_setgroups(&table->records->user_namespaces, current->user_namespace);
        kernel_ptable_unlock_word(&table->records->lock);
        if (!allowed) return -LINUX_EPERM;
    }
    uint32_t inline_groups[KERNEL_CRED_GROUPS_INLINE];
    uint32_t *groups = size <= KERNEL_CRED_GROUPS_INLINE ? inline_groups : malloc((size_t)size * sizeof(uint32_t));
    if (!groups) return -LINUX_ENOMEM;
    int64_t error = 0;
    if (size && guest_copy_in(task->process->memory, list, groups, (size_t)size * sizeof(uint32_t))) error = -LINUX_EFAULT;
    for (size_t i = 0; !error && i < size; ++i) {
        groups[i] = kernel_cred_canonical_id(task, KERNEL_GID_MAP, groups[i]);
        if (groups[i] == UINT32_MAX) error = -LINUX_EINVAL;
    }
    KernelCredentials cred = *current;
    if (!error && size <= KERNEL_CRED_GROUPS_INLINE) {
        error = kernel_cred_setgroups(&cred, groups, (size_t)size);
        if (!error) kernel_cred_commit(task, &cred);
    } else if (!error) {
        // More than the credentials keep: a list of the instance's, which the thread's record
        // retains as the credentials are committed, and this call's own reference then goes.
        uint32_t handle = 0;
        kernel_cred_sort_groups(groups, (size_t)size);
        // Without a record to hold it (a host without a table), there is nowhere to keep it.
        error = table && task->tid > 0 ? kernel_ptable_group_list_add(table, groups, (uint32_t)size, &handle)
                                       : -LINUX_ENOMEM;
        if (!error) error = kernel_cred_set_group_list(&cred, handle, (uint32_t)size);
        if (!error) kernel_cred_commit(task, &cred);
        if (handle) kernel_ptable_group_list_release(table, handle);
    }
    if (groups != inline_groups) free(groups);
    return error;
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
    if (header.pid && header.pid != kernel_gettid(task)) {
        KernelProcessTable *table = kernel_process_table(task->process);
        KernelPidRecord record;
        int32_t target = kernel_ptable_pid_resolve(table, task->process->pid, header.pid);
        if (!table || !target || kernel_ptable_get(table, target, &record) || record.state == KERNEL_PID_ZOMBIE)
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
    if (header.pid && header.pid != kernel_gettid(task)) return -LINUX_EPERM;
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

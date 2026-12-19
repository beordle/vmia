#ifndef ELF_RUNTIME_CORE_SYS_CRED_H
#define ELF_RUNTIME_CORE_SYS_CRED_H

// The credential system calls and where each thread's credentials are kept
// (refactor/15-credentials.md, sections 2 and 3). The rules are core/task/cred.h's; this file reads and
// writes guest memory and stores the results.
//
// A thread's credentials are its process table record's (core/instance/process_table.h); the thread works
// from its own copy, KernelTask.cred, which kernel_cred_commit keeps equal to the record.

#include "core/task/task.h"
#include "core/instance/user_namespace.h"

struct KernelProcessTable;
struct KernelProcessTable *kernel_cred_table(const KernelProcess *process);
int64_t kernel_sys_unshare(KernelTask *task, uint64_t flags);
uint32_t kernel_cred_guest_id(const KernelTask *task, KernelIdType type, uint32_t canonical);
uint32_t kernel_cred_canonical_id(const KernelTask *task, KernelIdType type, uint32_t id);
int kernel_cred_darwin_system_info(const KernelTask *task, const char *type);

// The credentials of `task`: its own, or the instance's initial ones for a task that has none.
const KernelCredentials *kernel_task_cred(const KernelTask *task);
// The calling thread's (kernel_current), or the instance's initial ones outside a system call.
const KernelCredentials *kernel_cred_current(void);
// Stores `cred` as `task`'s credentials: its copy, and its record in the process table.
void kernel_cred_commit(KernelTask *task, const KernelCredentials *cred);

// The credentials `task`'s process starts its program with (the instance's first process, one that
// `vmia exec` starts): committed, and its process dumpable as after an exec with them.
void kernel_cred_begin(KernelTask *task, const KernelCredentials *cred);
// The instance's first thread: the initial credentials (kernel_cred_initial), and the instance's
// identity into the process table's header. kernel_process_start calls it.
void kernel_cred_start(KernelTask *task);
// A process that the host made from its parent's state (a fork child, a restore): its identity and
// `task`'s credentials as the table has them.
void kernel_cred_adopt(KernelTask *task);

// The thread's credentials for the program execve starts, once past the point of no return: the
// set-ID bits of `file` (the program's stat), its file capabilities `caps` (NULL: none) and the
// capability sets (kernel_cred_exec). kernel_cred_exec_check has said they may be computed.
void kernel_cred_on_exec(KernelTask *task, const KernelStat *file, int nosuid, const KernelFileCaps *caps);
// Before the point of no return: 0, or the error execve fails with (-LINUX_EPERM: the file's
// effective bit asks for capabilities the bounding set withholds).
int kernel_cred_exec_check(KernelTask *task, const KernelStat *file, int nosuid, const KernelFileCaps *caps);
// The file capabilities execve gives the program whose `security.capability` attribute is
// `value` (`size` bytes) as the file system keeps it: 1 with *out, 0 when they do not count for
// `task` (their root is not root of its user namespace or an ancestor's: get_vfs_caps_from_disk's
// -ENODATA), or -LINUX_EINVAL for a value Linux does not read (execve fails).
int kernel_cred_file_caps(KernelTask *task, const void *value, size_t size, KernelFileCaps *out);

// The attribute calls on `security.capability` (security/commoncap.c), for the file with stat
// `file`: setxattr's value (`*size` bytes in `value`, which has room for
// KERNEL_FILE_CAPS_SIZE_3) as the file system is to keep it (cap_convert_nscap: revision 2, or
// 3 with the canonical rootid outside the initial user namespace): 0, -LINUX_EINVAL for a value
// of no revision setxattr takes or a rootid not mapped, -LINUX_EPERM without CAP_SETFCAP over the
// file (capable_wrt_inode_uidgid).
int kernel_cred_file_caps_set(KernelTask *task, const KernelStat *file, unsigned char *value, size_t *size);
// removexattr: 0 or -LINUX_EPERM, as for a set.
int kernel_cred_file_caps_remove(KernelTask *task, const KernelStat *file);
// getxattr: the kept value (`size` bytes in `value`, which has room for KERNEL_FILE_CAPS_SIZE_3)
// rewritten as `task` sees it (cap_inode_getsecurity): its size, -LINUX_EINVAL for a value of
// revision 1 or none, -LINUX_EOVERFLOW when its root is no root of `task`'s.
int64_t kernel_cred_file_caps_get(KernelTask *task, unsigned char *value, size_t size);

enum { KERNEL_GETUID, KERNEL_GETEUID, KERNEL_GETGID, KERNEL_GETEGID };
int64_t kernel_sys_getid(KernelTask *task, int which);
int64_t kernel_sys_setuid(KernelTask *task, uint64_t uid);
int64_t kernel_sys_setgid(KernelTask *task, uint64_t gid);
int64_t kernel_sys_setreuid(KernelTask *task, uint64_t ruid, uint64_t euid);
int64_t kernel_sys_setregid(KernelTask *task, uint64_t rgid, uint64_t egid);
int64_t kernel_sys_setresuid(KernelTask *task, uint64_t ruid, uint64_t euid, uint64_t suid);
int64_t kernel_sys_setresgid(KernelTask *task, uint64_t rgid, uint64_t egid, uint64_t sgid);
int64_t kernel_sys_getresuid(KernelTask *task, uint64_t ruid, uint64_t euid, uint64_t suid);
int64_t kernel_sys_getresgid(KernelTask *task, uint64_t rgid, uint64_t egid, uint64_t sgid);
int64_t kernel_sys_setfsuid(KernelTask *task, uint64_t fsuid);
int64_t kernel_sys_setfsgid(KernelTask *task, uint64_t fsgid);
int64_t kernel_sys_getgroups(KernelTask *task, uint64_t size, uint64_t list);
int64_t kernel_sys_setgroups(KernelTask *task, uint64_t size, uint64_t list);
int64_t kernel_sys_capget(KernelTask *task, uint64_t header, uint64_t data);
int64_t kernel_sys_capset(KernelTask *task, uint64_t header, uint64_t data);
// The credential options of prctl (kernel_cred_prctl): what prctl returns, or -LINUX_ENOSYS for
// another option.
int64_t kernel_sys_prctl_cred(KernelTask *task, const uint64_t args[6]);

#endif

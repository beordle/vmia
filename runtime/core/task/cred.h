#ifndef ELF_RUNTIME_CORE_CRED_H
#define ELF_RUNTIME_CORE_CRED_H

// Credentials and the permission rules of Linux (refactor/15-credentials.md).
//
// A KernelCredentials is a value: nothing changes one in place. A system call copies the thread's
// credentials, computes the new value with the functions below, and stores the whole value
// (kernel_cred_commit, core/task/sys_cred.h). Every function here is pure: it reads its arguments and
// the instance's configuration, and returns 0 or a negative Linux errno, writing its result only
// when it succeeds. IDs are canonical within the VMIA instance. User namespaces translate
// IDs at the Linux ABI boundary and scope capabilities (core/instance/user_namespace.h).

#include "core/types.h"

#include <stdint.h>

enum {
    KERNEL_NGROUPS_MAX = 65536,     // the most supplementary groups a thread has (Linux's NGROUPS_MAX)
    KERNEL_CRED_GROUPS_INLINE = 32, // the most kept in the credentials themselves; more are a list
    KERNEL_CAP_LAST = 40,    // CAP_CHECKPOINT_RESTORE
};

// Capabilities, as Linux numbers them.
enum {
    KERNEL_CAP_CHOWN = 0,
    KERNEL_CAP_DAC_OVERRIDE = 1,
    KERNEL_CAP_DAC_READ_SEARCH = 2,
    KERNEL_CAP_FOWNER = 3,
    KERNEL_CAP_FSETID = 4,
    KERNEL_CAP_KILL = 5,
    KERNEL_CAP_SETGID = 6,
    KERNEL_CAP_SETUID = 7,
    KERNEL_CAP_SETPCAP = 8,
    KERNEL_CAP_LINUX_IMMUTABLE = 9,
    KERNEL_CAP_NET_BIND_SERVICE = 10,
    KERNEL_CAP_NET_ADMIN = 12,
    KERNEL_CAP_NET_RAW = 13,
    KERNEL_CAP_IPC_LOCK = 14,
    KERNEL_CAP_IPC_OWNER = 15,
    KERNEL_CAP_SYS_CHROOT = 18,
    KERNEL_CAP_SYS_PTRACE = 19,
    KERNEL_CAP_SYS_ADMIN = 21,
    KERNEL_CAP_SYS_BOOT = 22,
    KERNEL_CAP_SYS_NICE = 23,
    KERNEL_CAP_SYS_RESOURCE = 24,
    KERNEL_CAP_SYS_TIME = 25,
    KERNEL_CAP_MKNOD = 27,
    KERNEL_CAP_SETFCAP = 31,
    KERNEL_CAP_MAC_OVERRIDE = 32,
    KERNEL_CAP_SYSLOG = 34,
    KERNEL_CAP_WAKE_ALARM = 35,
    KERNEL_CAP_BLOCK_SUSPEND = 36,
};

#define KERNEL_CAP_BIT(cap) (UINT64_C(1) << (cap))
#define KERNEL_CAP_FULL ((UINT64_C(1) << (KERNEL_CAP_LAST + 1)) - 1)
// The capabilities a file-system id of 0 brings (CAP_FS_MASK).
#define KERNEL_CAP_FS_MASK                                                                               \
    (KERNEL_CAP_BIT(KERNEL_CAP_CHOWN) | KERNEL_CAP_BIT(KERNEL_CAP_DAC_OVERRIDE) |                       \
     KERNEL_CAP_BIT(KERNEL_CAP_DAC_READ_SEARCH) | KERNEL_CAP_BIT(KERNEL_CAP_FOWNER) |                    \
     KERNEL_CAP_BIT(KERNEL_CAP_FSETID) | KERNEL_CAP_BIT(KERNEL_CAP_LINUX_IMMUTABLE) |                   \
     KERNEL_CAP_BIT(KERNEL_CAP_MAC_OVERRIDE) | KERNEL_CAP_BIT(KERNEL_CAP_MKNOD))

// securebits (prctl PR_SET_SECUREBITS), each with its lock one bit above.
enum {
    KERNEL_SECBIT_NOROOT = 1 << 0,
    KERNEL_SECBIT_NO_SETUID_FIXUP = 1 << 2,
    KERNEL_SECBIT_KEEP_CAPS = 1 << 4,
    KERNEL_SECBIT_KEEP_CAPS_LOCKED = 1 << 5,
    KERNEL_SECBIT_NO_CAP_AMBIENT_RAISE = 1 << 6,
    KERNEL_SECBIT_ALL = 0x55,
    KERNEL_SECBIT_ALL_LOCKS = 0xaa,
};

// A thread's credentials: Linux's struct cred, kept in the process table's record
// (core/instance/process_table.h). A snapshot writes them field by field (core/snapshot/snapshot_process_table.h).
typedef uint32_t KernelUserNamespaceId; // 0 is the instance's initial user namespace

typedef struct KernelCredentials {
    uint32_t uid, euid, suid, fsuid;
    uint32_t gid, egid, sgid, fsgid;
    uint64_t cap_inheritable, cap_permitted, cap_effective, cap_bounding, cap_ambient;
    uint32_t securebits;
    uint8_t no_new_privs;
    uint8_t reserved[3];
    uint32_t ngroups; // supplementary groups, at most KERNEL_NGROUPS_MAX
    KernelUserNamespaceId user_namespace;
    // Where the groups are: up to KERNEL_CRED_GROUPS_INLINE, the first ngroups of `groups` (and
    // group_list 0); more, the instance's list `group_list` (core/task/group_lists.h), which the
    // process table's record holding these credentials retains (and `groups` all 0). Sorted either way.
    uint32_t group_list;
    uint32_t reserved2;
    uint32_t groups[KERNEL_CRED_GROUPS_INLINE];
} KernelCredentials;

enum { KERNEL_ID_KEEP = -1 }; // an id argument that leaves the id as it is ((uid_t)-1)

// ---- The instance's identity ----------------------------------------------------------------------

// The identity the instance starts with (--user UID[:GID], root by default) and whether execve
// honors set-user-ID and set-group-ID bits (--allow-setuid). The identity is also the standard
// user: the owner of host files that record none (refactor/15-credentials.md, section 4).
typedef struct {
    uint32_t uid, gid;
    int allow_setuid;
} KernelIdentity;

// Sets the instance's identity, before its first process starts (a worker's start-up).
void kernel_identity_configure(const KernelIdentity *identity);
const KernelIdentity *kernel_identity(void);
// "UID" or "UID:GID", decimal: 0, or -LINUX_EINVAL.
int kernel_identity_parse(const char *text, KernelIdentity *out);
// Configures the identity a worker is given: `user` as --user takes it (NULL or "": root), and
// set-ID bits honored when `allow_setuid` is "1" (--user and --allow-setuid). 0, or
// -LINUX_EINVAL for a `user` that is not UID[:GID].
int kernel_identity_setup(const char *user, const char *allow_setuid);
// The credentials of the instance's first process: root's, or a plain user's (no capabilities but
// the bounding set) for another uid.
const KernelCredentials *kernel_cred_initial(void);
KernelCredentials kernel_cred_make(uint32_t uid, uint32_t gid);

// ---- Questions ------------------------------------------------------------------------------------

// Existing resource checks target the initial user namespace, as Linux's capable() does.
int kernel_cred_capable(const KernelCredentials *cred, int capability);
int kernel_cred_effective_cap(const KernelCredentials *cred, int capability);
// The instance's group lists, which credentials of more than KERNEL_CRED_GROUPS_INLINE groups name:
// set by each host process as it attaches to the instance's memory (NULL: none, as without a table).
struct KernelGroupLists;
void kernel_cred_group_lists_attach(const struct KernelGroupLists *lists);
// The supplementary groups, sorted: their count, and *groups. The groups of a thread's own
// credentials, or of a copy taken under the process table's lock while that lock is held
// (another thread's: kernel_ptable_cred_groups). 0 for a list that is not there.
uint32_t kernel_cred_groups(const KernelCredentials *cred, const uint32_t **groups);
// Whether `gid` is the file-system gid or a supplementary group (in_group_p).
int kernel_cred_in_group(const KernelCredentials *cred, uint32_t gid);
// The same for the effective gid (in_egroup_p).
int kernel_cred_in_egroup(const KernelCredentials *cred, uint32_t gid);

// ---- Transitions ----------------------------------------------------------------------------------
// Each changes *cred only when it returns 0; ids of KERNEL_ID_KEEP (as uint32_t) keep the id.

int kernel_cred_setuid(KernelCredentials *cred, uint32_t uid, uint32_t root);
int kernel_cred_setgid(KernelCredentials *cred, uint32_t gid);
int kernel_cred_setreuid(KernelCredentials *cred, uint32_t ruid, uint32_t euid, uint32_t root);
int kernel_cred_setregid(KernelCredentials *cred, uint32_t rgid, uint32_t egid);
int kernel_cred_setresuid(KernelCredentials *cred, uint32_t ruid, uint32_t euid, uint32_t suid, uint32_t root);
int kernel_cred_setresgid(KernelCredentials *cred, uint32_t rgid, uint32_t egid, uint32_t sgid);
// setfsuid and setfsgid: return the old id, whatever happens (as Linux).
uint32_t kernel_cred_setfsuid(KernelCredentials *cred, uint32_t fsuid, uint32_t root);
uint32_t kernel_cred_setfsgid(KernelCredentials *cred, uint32_t fsgid);
// setgroups: `count` groups, any order, kept in the credentials themselves. -EPERM without
// CAP_SETGID, -EINVAL beyond NGROUPS_MAX, -ENOMEM beyond KERNEL_CRED_GROUPS_INLINE: those are made
// a list of the instance first (kernel_ptable_group_list_add), which kernel_cred_set_group_list takes.
int kernel_cred_setgroups(KernelCredentials *cred, const uint32_t *groups, size_t count);
// setgroups of the instance's list `list` of `count` groups, more than KERNEL_CRED_GROUPS_INLINE.
int kernel_cred_set_group_list(KernelCredentials *cred, uint32_t list, uint32_t count);
// Sorts groups as the credentials keep them (Linux's groups_sort).
void kernel_cred_sort_groups(uint32_t *groups, size_t count);
// capset of the caller's own sets.
int kernel_cred_capset(KernelCredentials *cred, uint64_t effective, uint64_t permitted, uint64_t inheritable);
// The credential parts of prctl: PR_GET_KEEPCAPS, PR_SET_KEEPCAPS, PR_CAPBSET_READ,
// PR_CAPBSET_DROP, PR_GET_SECUREBITS, PR_SET_SECUREBITS, PR_SET_NO_NEW_PRIVS,
// PR_GET_NO_NEW_PRIVS and PR_CAP_AMBIENT, with prctl's arguments (args[0] the option). Returns what
// prctl returns, -LINUX_ENOSYS for another option; *changed tells whether *cred changed.
int64_t kernel_cred_prctl(KernelCredentials *cred, int option, const uint64_t args[6], int *changed);

// ---- File capabilities (security.capability) ------------------------------------------------------
//
// The value of a file's security.capability attribute (refactor/15-credentials.md, section 28),
// Linux's struct vfs_cap_data (revision 2, 20 bytes; revision 1, 12 bytes, which only a file may
// still hold) or vfs_ns_cap_data (revision 3, 24 bytes, with the uid that is root for them),
// little-endian. File systems keep the bytes as the kernel gives them (canonical ids); the
// conversions are Linux's cap_convert_nscap and cap_inode_getsecurity (core/task/sys_cred.h),
// made where the attribute calls are (core/fd/sys_file.c), whatever file system the file is on.
#define KERNEL_FCAPS_XATTR "security.capability"
enum {
    KERNEL_FCAPS_SIZE_V1 = 12, // XATTR_CAPS_SZ_1
    KERNEL_FCAPS_SIZE_V2 = 20,
    KERNEL_FCAPS_SIZE_V3 = 24,
    KERNEL_FCAPS_MAX = 24,
    KERNEL_FCAPS_REVISION_1 = 0x01000000,
    KERNEL_FCAPS_REVISION_2 = 0x02000000,
    KERNEL_FCAPS_REVISION_3 = 0x03000000,
    KERNEL_FCAPS_REVISION_MASK = 0xff000000,
    KERNEL_FCAPS_EFFECTIVE = 0x000001,
};

typedef struct {
    uint64_t permitted, inheritable;
    uint32_t rootid; // canonical: 0 for a revision 1 or 2 value
    uint8_t effective;
} KernelFileCaps;

// 0 with *out for a value setxattr takes (validheader: a revision 2 value of 20 bytes, a revision 3
// one of 24), -LINUX_EINVAL otherwise.
int kernel_fcaps_decode(const void *value, size_t size, KernelFileCaps *out);
// The same for a value an execve reads from the file (get_vfs_caps_from_disk), which takes revision
// 1 too. The sets keep the bits Linux has.
int kernel_fcaps_read(const void *value, size_t size, KernelFileCaps *out);
// The bytes of `caps`: revision 2 when `v2`, else revision 3 with `rootid`. Returns their length.
size_t kernel_fcaps_encode(const KernelFileCaps *caps, int v2, uint32_t rootid, unsigned char out[KERNEL_FCAPS_MAX]);

// execve of a file with stat `file` and file capabilities `fcaps` (NULL: none, or none that count:
// a root id that is not root of the caller's user namespace) on a mount that is `nosuid` or not: the
// new credentials, and whether the program runs in secure mode (AT_SECURE), as
// cap_bprm_creds_from_file computes them. Set-ID bits and file capabilities count only when the
// instance allows them (KernelIdentity.allow_setuid, as Linux's nosuid governs both) and the mount
// does; set-ID bits not under no_new_privs, which also keeps the file's capabilities from adding to
// the permitted set. Returns 0, or -LINUX_EPERM with *cred unchanged for a file whose effective bit
// asks for permitted capabilities the bounding set does not let it have (execve fails then).
int kernel_cred_exec(KernelCredentials *cred, const KernelStat *file, const KernelFileCaps *fcaps, uint32_t root_uid,
                     int nosuid, int *secure);

// ---- Permissions ----------------------------------------------------------------------------------

enum { KERNEL_MAY_EXECUTE = 1, KERNEL_MAY_WRITE = 2, KERNEL_MAY_READ = 4 };

// generic_permission: may `cred` access a file of `mode`, `uid` and `gid` as `access` asks
// (KERNEL_MAY_*)? 0 or -LINUX_EACCES.
int kernel_cred_permission(const KernelCredentials *cred, uint32_t mode, uint32_t uid, uint32_t gid, unsigned access);

// The same with the file's access ACL (core/fs/posix_acl.h), NULL for a file without one.
struct KernelAcl;
int kernel_cred_permission_acl(const KernelCredentials *cred, uint32_t mode, uint32_t uid, uint32_t gid,
                               const struct KernelAcl *acl, unsigned access);
// Whether the thread may skip the stat a permission check needs, because its capabilities grant
// every read, write and search whatever the file (CAP_DAC_OVERRIDE and CAP_DAC_READ_SEARCH).
int kernel_cred_overrides(const KernelCredentials *cred);
// The owner of a file, or CAP_FOWNER (inode_owner_or_capable).
int kernel_cred_owns(const KernelCredentials *cred, uint32_t uid);
// Making an entry in directory `dir`: write and search. 0 or -EACCES.
int kernel_cred_may_create(const KernelCredentials *cred, const KernelStat *dir);
// Making a hard link to `source` under fs.protected_hardlinks, which the instance always has
// (Linux's may_linkat): its owner and CAP_FOWNER may; anyone else only to a regular file without
// set-user-ID or executable set-group-ID that they may read and write. 0 or -LINUX_EPERM.
int kernel_cred_may_link(const KernelCredentials *cred, const KernelStat *source);
// Removing (or replacing) `victim` from `dir`: write and search, and the sticky bit's rule.
// 0, -EACCES or -EPERM.
int kernel_cred_may_delete(const KernelCredentials *cred, const KernelStat *dir, const KernelStat *victim);
// The sticky bit's rule alone (check_sticky): in a sticky `dir`, only the owner of `victim` or of
// `dir`, or CAP_FOWNER, removes it. 0 or -EPERM.
int kernel_cred_sticky(const KernelCredentials *cred, const KernelStat *dir, const KernelStat *victim);
// chmod of a file with stat `file` to *mode (07777): -EPERM for one the caller may not change;
// drops S_ISGID from *mode where Linux does.
// The mode bits (07777) of `mode` that a write, a change of size or a chown leaves (Linux's
// should_remove_suid and setattr_should_drop_sgid): S_ISUID goes, and S_ISGID where group execute
// is set (without it S_ISGID marks mandatory locking, and stays). A directory keeps both.
uint32_t kernel_mode_without_privs(uint32_t mode);
int kernel_cred_may_chmod(const KernelCredentials *cred, const KernelStat *file, uint32_t *mode);
// chown of a file with stat `file` to *uid and *gid (KERNEL_ID_KEEP keeps one): -EPERM, or 0 with
// the owner, group and mode (07777) the file gets.
int kernel_cred_may_chown(const KernelCredentials *cred, const KernelStat *file, uint32_t *uid, uint32_t *gid,
                          uint32_t *mode);
// utimensat: `explicit_times` when either time is given (not now, not omitted), `touch` when both
// are now. 0, -EPERM or -EACCES.
int kernel_cred_may_utimes(const KernelCredentials *cred, const KernelStat *file, int explicit_times, int touch);
// The owner, group and mode (*mode, type included) of a new file in directory `dir` (NULL: none
// known): the caller's file-system ids, the directory's group when it is set-group-ID, which a
// new directory inherits.
void kernel_cred_new_owner(const KernelCredentials *cred, const KernelStat *dir, uint32_t *mode, uint32_t *uid,
                           uint32_t *gid);
// May `sender` send `signal` to a thread whose real and saved uids are `uid` and `suid`?
// `same_session` for SIGCONT's exception. 0 or -EPERM.
int kernel_cred_may_signal(const KernelCredentials *sender, uint32_t uid, uint32_t suid, int signal, int same_session);

#endif

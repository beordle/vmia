#ifndef VMIA_CORE_DARWIN_PTABLE_H
#define VMIA_CORE_DARWIN_PTABLE_H

// The process table's part that is Darwin's (refactor/48-personality.md, section 3.5): what XNU keeps
// of a process that Linux does not, in an area beside the table that the table's lock guards too
// (KernelPidTable.personality_area). core/ knows it only as a KernelPtablePersonality.

#include "core/instance/process_table.h"
#include "core/policy.h"

enum {
    KERNEL_DARWIN_LOGIN_BYTES = 255,
    KERNEL_DARWIN_MEMPATH_BYTES = 1024,
    KERNEL_DARWIN_CONTAINERS = 1024,
    KERNEL_DARWIN_CONTAINER_TOKEN = 33, // 128 random bits as hex, plus NUL
    KERNEL_DARWIN_FILE_EXTENSIONS = 512,
    KERNEL_DARWIN_FILE_EXTENSION_TOKEN = 65, // 256 random bits as hex, plus NUL
    KERNEL_DARWIN_COALITION_TYPES = 2,
    KERNEL_DARWIN_COALITIONS = 4096,
    KERNEL_DARWIN_SANDBOX_SLOTS = 256,
    KERNEL_DARWIN_SANDBOX_POOL_BYTES = 4 * 1024 * 1024,
    KERNEL_DARWIN_ENTITLEMENTS_BYTES = 32768,
};

typedef struct {
    uint64_t id[KERNEL_DARWIN_COALITION_TYPES];
    uint32_t role[KERNEL_DARWIN_COALITION_TYPES];
} KernelDarwinCoalitionMembership;

typedef struct {
    uint64_t id, owner;
    uint64_t write_threshold, write_bytes;
    int64_t write_epoch_ns;
    int32_t owner_pid;
    uint32_t flags;
    uint8_t type, terminating;
    char name[32];
} KernelDarwinCoalition;

typedef struct {
    _Atomic uint32_t state; // 0=free, 1=pending, 2=done, 3=in_progress, 4=filling
    int32_t target_pid;
    KernelObjectId object;
    uint64_t address, size, mask, offset;
    uint32_t flags, copy, protection, maximum, inheritance;
    int32_t result;
} KernelDarwinRemoteMap;

enum { KERNEL_DARWIN_REMOTE_MAPS = 8 };

typedef struct {
    uint32_t role;
    uint32_t suppression[9];
} KernelDarwinTaskPolicy;

typedef struct {
    uint32_t size;
    uint32_t xml_size;
    uint8_t has_cdhash, identity_verified;
    uint8_t cdhash[20];
    char identity[128];
    char team_id[32];
    uint8_t bytes[KERNEL_DARWIN_ENTITLEMENTS_BYTES];
    uint8_t xml_bytes[KERNEL_DARWIN_ENTITLEMENTS_BYTES];
} KernelDarwinEntitlements;

typedef struct {
    uint32_t offset, size;
    uint16_t references, reserved;
} KernelDarwinSandboxPolicy;

typedef struct {
    uint32_t owner;
    char path[KERNEL_PID_EXE];
    char identity[sizeof(((KernelDarwinEntitlements *)0)->identity)];
} KernelDarwinContainer;

typedef struct {
    int32_t issuer_pid;
    int32_t target_pid;
    uint32_t target_version;
    int32_t owner_pid;
    uint32_t owner_version;
    uint32_t writable;
    uint64_t handle;
    char token[KERNEL_DARWIN_FILE_EXTENSION_TOKEN];
    char path[KERNEL_DARWIN_MEMPATH_BYTES];
} KernelDarwinFileExtension;

// Of the process or thread record in the same slot, while `identity` is that record's: any other
// value reads as a record's without a Darwin state, and the first to change it zeroes it. So a
// process that no Darwin program has to do with never has one.
typedef struct {
    uint64_t identity;
    char login[KERNEL_DARWIN_LOGIN_BYTES]; // BSD session login, inherited across fork and exec
    KernelDarwinCoalitionMembership coalitions;
    int32_t responsible_pid;
    uint64_t responsible_identity; // attribution survives exit without aliasing a recycled PID
    uint64_t parent_identity; // original parent, even after reparenting
    uint32_t audit_version;
    uint32_t parent_version;
    uint8_t executable_uuid[16];
    uint32_t build_platform; // Mach-O deployment target, not a trust decision
    uint16_t dirty_flags; // activity tracking options and current dirty state
    uint8_t memorystatus_managed; // MEMORYSTATUS_CMD_SET_PROCESS_IS_MANAGED
    uint8_t pid_suspended; // pid_suspend / pid_resume state
    uint8_t jetsam_priority_set; // MEMORYSTATUS_CMD_SET_PRIORITY_PROPERTIES seen
    uint8_t jetsam_evicted; // already chosen for kernel jetsam SIGKILL
    int32_t jetsam_priority; // XNU jetsam priority band (<=3 background/idle, >=10 foreground)
    uint64_t suspended_at_ns; // monotonic timestamp when suspended or lowered to background band
    uint64_t clean_since_ns; // monotonic timestamp when ALLOWS_IDLE_EXIT process became clean
    uint16_t sandbox; // one-based immutable policy slot shared with fork descendants
    uint8_t sandbox_permissive; // --unsandboxed fallback: sandbox_check(pid, NULL, 0) reports 1
    uint8_t platform_binary;
    // Process-local app container. A pending token becomes a handle on consumption.
    uint16_t container_slot;
    char container_token[KERNEL_DARWIN_CONTAINER_TOKEN];
    uint64_t container_handle;
    KernelDarwinTaskPolicy task_policy;
    int8_t nice;
    uint8_t disk_policy, bg_disk_policy; // process policies inherited on fork
    uint8_t thread_disk_policy; // first thread's in a process record
    uint8_t vfs_policy[16]; // IOPOL_TYPE_VFS_* process policies inherited on fork
    uint8_t thread_vfs_policy[16]; // IOPOL_TYPE_VFS_* per-thread policies
} KernelDarwinRecord;

typedef struct {
    _Atomic uint32_t used; // some record has a state: until then a new process has nothing to inherit
    uint64_t boot_salt[2]; // generated on the first Mach-O exec in the instance
    char mempath[KERNEL_DARWIN_MEMPATH_BYTES]; // the guest's Jetsam properties path
    uint32_t jetsam_budget; // 0 = unlimited; >0 = dynamic live process budget (e.g. Android phantom cap)
    uint8_t jetsam_budget_set;
    uint64_t last_coalition;
    KernelDarwinCoalition coalitions[KERNEL_DARWIN_COALITIONS];
    // Append-only during a boot. The count publishes immutable entries to path walkers.
    _Atomic uint32_t container_count;
    KernelDarwinContainer containers[KERNEL_DARWIN_CONTAINERS];
    unsigned sandbox_schema;
    int32_t init;
    uint64_t init_identity;
    _Atomic uint32_t remote_map_pending;
    KernelDarwinRemoteMap remote_maps[KERNEL_DARWIN_REMOTE_MAPS];
    KernelDarwinSandboxPolicy sandbox_policies[KERNEL_DARWIN_SANDBOX_SLOTS];
    uint8_t sandbox_pool[KERNEL_DARWIN_SANDBOX_POOL_BYTES];
    KernelDarwinEntitlements entitlements[KERNEL_PID_SLOTS]; // indexed by process record slot
    uint32_t file_extension_next;
    KernelDarwinFileExtension file_extensions[KERNEL_DARWIN_FILE_EXTENSIONS];
    KernelDarwinRecord records[KERNEL_PID_SLOTS];
} KernelDarwinProcessArea;

// Formats `area`, zeroed memory in the mapping that holds `records`, as its table's.
void kernel_ptable_darwin_format(KernelPidTable *records, KernelDarwinProcessArea *area);
// Makes this view of the table keep the area up with its records: nothing where it has none.
void kernel_ptable_darwin_attach(KernelProcessTable *table);
// The table's area, NULL without one.
KernelDarwinProcessArea *kernel_ptable_darwin_area(const KernelPidTable *records);
// The Sandbox's rules that the instance's processes follow (DarwinSandboxSchema), 0 for none.
unsigned kernel_ptable_darwin_sandbox_schema(const KernelProcessTable *table);
// `record`'s state in a table that has an area, made when it has none; and what it reads as, zeroes
// without one. Under the table's lock.
KernelDarwinRecord *kernel_ptable_darwin_record(KernelPidTable *records, const KernelPidRecord *record);
const KernelDarwinRecord *kernel_ptable_darwin_peek(const KernelPidTable *records, const KernelPidRecord *record);
// Copies of the record of `id` and of its state: 0, or -ESRCH.
int kernel_ptable_darwin_get(KernelProcessTable *table, int32_t id, KernelPidRecord *out, KernelDarwinRecord *darwin);

void kernel_ptable_darwin_responsibility_on_exec(KernelProcessTable *table, int32_t pid, int disclaim);
int kernel_ptable_darwin_responsibility(KernelProcessTable *table, int32_t observer, int32_t target,
                                       uint64_t *pid, uint64_t *identity);
enum KernelDarwinDirtyOperation {
    KERNEL_DARWIN_DIRTY_TRACK = 1, KERNEL_DARWIN_DIRTY_SET, KERNEL_DARWIN_DIRTY_GET, KERNEL_DARWIN_DIRTY_CLEAR,
};
int kernel_ptable_darwin_dirty(KernelProcessTable *table, int32_t observer, int32_t target,
                              const KernelCredentials *caller, uint32_t operation, uint32_t flags);
int kernel_ptable_darwin_memorystatus_managed(KernelProcessTable *table, int32_t observer, int32_t target,
                                              int set, int *managed);
int kernel_ptable_darwin_set_suspended(KernelProcessTable *table, int32_t observer, int32_t target,
                                       int suspended, uint64_t now_ns);
int kernel_ptable_darwin_set_jetsam_priority(KernelProcessTable *table, int32_t observer, int32_t target,
                                             int32_t priority, uint64_t now_ns);
void kernel_ptable_darwin_set_jetsam_budget(KernelProcessTable *table, uint32_t budget);
int32_t kernel_ptable_darwin_pick_jetsam_victim(KernelProcessTable *table, int32_t observer,
                                                int32_t exclude_pid, uint32_t default_budget,
                                                uint64_t now_ns);
enum KernelDarwinPriorityScope { DARWIN_PRIORITY_PROCESS, DARWIN_PRIORITY_GROUP, DARWIN_PRIORITY_USER };
int kernel_ptable_darwin_priority(KernelProcessTable *table, int32_t observer, const KernelCredentials *caller,
                                 enum KernelDarwinPriorityScope scope, uint32_t who, int set, int *nice);
// child == 0 selects the caller. Remote calls require a directly received
// self right and the identity and image version recorded at receive time.
int kernel_ptable_darwin_task_policy(KernelProcessTable *table, int32_t caller, int32_t child,
                                     uint64_t identity, uint32_t version, int suppression, int set,
                                     KernelDarwinTaskPolicy *policy);
enum KernelDarwinDiskScope { DARWIN_DISK_PROCESS, DARWIN_DISK_THREAD, DARWIN_DISK_BACKGROUND };
int kernel_ptable_darwin_disk_policy(KernelProcessTable *table, int32_t pid, int32_t tid,
                                    enum KernelDarwinDiskScope scope, int set, int32_t *policy);
int kernel_ptable_darwin_vfs_policy(KernelProcessTable *table, int32_t pid, int32_t tid,
                                   enum KernelDarwinDiskScope scope, int32_t type, int set, int32_t *policy);
// Caller has verified the platform app-container authority entitlement.
int kernel_ptable_register_darwin_container(KernelProcessTable *table, int32_t pid, uint32_t owner, const char *path);
int kernel_ptable_darwin_container_registered(KernelProcessTable *table, const char *path);
int kernel_ptable_issue_darwin_container(KernelProcessTable *table, int32_t issuer, int32_t pid, uint32_t version,
                                         const char *path, const char token[KERNEL_DARWIN_CONTAINER_TOKEN]);
int kernel_ptable_consume_darwin_container(KernelProcessTable *table, int32_t pid,
                                           const char token[KERNEL_DARWIN_CONTAINER_TOKEN], uint64_t handle);
int kernel_ptable_release_darwin_container(KernelProcessTable *table, int32_t pid, uint64_t handle);
int kernel_ptable_darwin_container_access(KernelProcessTable *table, int32_t pid, uint32_t uid, const char *path);
int kernel_ptable_issue_darwin_extension(KernelProcessTable *table, int32_t issuer, int32_t pid, uint32_t version,
                                         const char *path, int writable,
                                         const char token[KERNEL_DARWIN_FILE_EXTENSION_TOKEN]);
int kernel_ptable_consume_darwin_extension(KernelProcessTable *table, int32_t pid,
                                           const char token[KERNEL_DARWIN_FILE_EXTENSION_TOKEN], uint64_t handle);
int kernel_ptable_release_darwin_extension(KernelProcessTable *table, int32_t pid, uint64_t handle);
int kernel_ptable_install_darwin_sandbox(KernelProcessTable *table, int32_t pid, const uint8_t *bytes, size_t size);
void kernel_ptable_set_darwin_platform(KernelProcessTable *table, int32_t pid, int verified);
struct DarwinSandboxFile;
int kernel_ptable_prepare_darwin_exec(KernelProcessTable *table, int32_t pid, int interpreter,
                                     const struct DarwinSandboxFile *file, const char *subject_path,
                                     uint16_t *release_policy);
void kernel_ptable_finish_darwin_exec(KernelProcessTable *table, int32_t pid, uint16_t release_policy,
                                     const void *entitlements, uint32_t size,
                                     const void *xml_entitlements, uint32_t xml_size,
                                     const uint8_t *cdhash, const char *identity, const char *team_id,
                                     int identity_verified, uint32_t build_platform);
enum KernelDarwinSignatureQuery { KERNEL_DARWIN_SIGNING_BLOBS, KERNEL_DARWIN_SIGNING_METADATA };
int kernel_ptable_darwin_signature(KernelProcessTable *table, int32_t observer, int32_t pid, uint32_t version,
                                  uint32_t *status, KernelDarwinEntitlements *entitlements,
                                  enum KernelDarwinSignatureQuery query);
int kernel_ptable_darwin_get_entitlements(KernelProcessTable *table, int32_t pid, KernelDarwinEntitlements *out,
                                          uint32_t *audit_version);
void kernel_ptable_darwin_restore_entitlements(KernelProcessTable *table, int32_t pid,
                                               const KernelDarwinEntitlements *in, uint32_t audit_version);
// A negative version selects a PID-only query. A NULL argument queries whether a policy is installed.
int kernel_ptable_check_darwin_sandbox(KernelProcessTable *table, int32_t observer, int32_t pid, int32_t version,
                                     unsigned operation, unsigned filter, const char *argument, const char *mount_path);
int kernel_ptable_capture_darwin_sandbox(KernelProcessTable *table, int32_t observer, int32_t pid, uint32_t version,
                                        uint8_t *out, size_t capacity, size_t *out_size, int *platform);
// With no file path, checks whether the operation is unconditionally allowed.
int kernel_ptable_darwin_sandbox_file(KernelProcessTable *table, int32_t pid, KernelPolicyFileOp op,
                                     const struct DarwinSandboxFile *file);
int kernel_ptable_darwin_sandbox_path(KernelProcessTable *table, int32_t pid, KernelPolicyFileOp op,
                                     const char *path, const char *mount_path);
int kernel_ptable_darwin_sandbox_socket(KernelProcessTable *table, int32_t pid, unsigned operation,
                                       const char *path, unsigned socket);
int kernel_ptable_darwin_sandbox_shm(KernelProcessTable *table, int32_t pid,
                                    KernelPolicyShmOp op, const char *name);
enum KernelDarwinSandboxSysVOp {
    KERNEL_DARWIN_SYSV_MSG, KERNEL_DARWIN_SYSV_SEM, KERNEL_DARWIN_SYSV_SHM,
};
int kernel_ptable_darwin_sandbox_sysv(KernelProcessTable *table, int32_t pid, enum KernelDarwinSandboxSysVOp op);
int kernel_ptable_darwin_sandbox_host_port(KernelProcessTable *table, int32_t pid);
int kernel_ptable_darwin_sandbox_setugid(KernelProcessTable *table, int32_t pid);
int kernel_ptable_darwin_sandbox_fork(KernelProcessTable *table, int32_t pid);
int kernel_ptable_darwin_sandbox_codesign(KernelProcessTable *table, int32_t observer, int32_t target, int entitlements);
int kernel_ptable_darwin_sandbox_sysctl(KernelProcessTable *table, int32_t pid, const char *name, int write);
int kernel_ptable_darwin_sandbox_fsctl(KernelProcessTable *table, int32_t pid, uint32_t command);
int kernel_ptable_darwin_sandbox_camera(KernelProcessTable *table, int32_t pid);
int kernel_ptable_darwin_sandbox_info(KernelProcessTable *table, int32_t pid, const char *type);
struct DarwinSandboxIOClient;
int kernel_ptable_darwin_sandbox_iokit_open(KernelProcessTable *table, int32_t pid,
                                          const struct DarwinSandboxIOClient *client);
int kernel_ptable_darwin_sandbox_iokit_property(KernelProcessTable *table, int32_t pid, const char *key);
int kernel_ptable_darwin_sandbox_audit(KernelProcessTable *table, int32_t pid);
static inline uint32_t kernel_darwin_pid_version(uint64_t identity) {
    return identity ? (uint32_t)((identity - 1) % INT32_MAX) + 1 : 0;
}
static inline uint32_t kernel_darwin_process_version(const KernelPidRecord *process, const KernelDarwinRecord *darwin) {
    return darwin->audit_version ? darwin->audit_version : kernel_darwin_pid_version(process->identity);
}
// Select a regular PID for the initial standalone Mach-O before executing it.
int kernel_ptable_darwin_start_client(KernelProcessTable *table);
int kernel_ptable_darwin_start_init(KernelProcessTable *table, int32_t pid);
int kernel_ptable_darwin_join_init(KernelProcessTable *table, int32_t pid);
int kernel_ptable_darwin_is_init(KernelProcessTable *table, int32_t pid);
// Darwin proc_info uses ids in the caller's PID namespace.
int kernel_ptable_darwin_pidinfo(KernelProcessTable *table, int32_t observer, int32_t pid, int include_zombie,
                                 const KernelCredentials *same_user, KernelPidRecord *out,
                                 KernelDarwinRecord *darwin);
int kernel_ptable_darwin_pidpath(KernelProcessTable *table, int32_t observer, int32_t pid,
                                 char *out, size_t capacity);
enum KernelDarwinProcList {
    KERNEL_DARWIN_PROC_ALL = 1,
    KERNEL_DARWIN_PROC_PGRP = 2,
    KERNEL_DARWIN_PROC_UID = 4,
    KERNEL_DARWIN_PROC_RUID = 5,
    KERNEL_DARWIN_PROC_PPID = 6,
};
int kernel_ptable_darwin_listpids(KernelProcessTable *table, int32_t observer, unsigned type, uint32_t filter,
                                  int32_t *ids, unsigned capacity);
// Policy check for guest operations that already resolved their canonical process ids.
int kernel_ptable_darwin_proc_access(KernelProcessTable *table, int32_t observer, int32_t target,
                                     unsigned operation);
int kernel_ptable_darwin_login(KernelProcessTable *table, int32_t pid,
                              char login[KERNEL_DARWIN_LOGIN_BYTES], int set);
int kernel_ptable_darwin_mempath(KernelProcessTable *table, char mempath[KERNEL_DARWIN_MEMPATH_BYTES], int set);
int kernel_ptable_darwin_external_root(KernelProcessTable *table);
int kernel_ptable_create_coalition(KernelProcessTable *table, int32_t pid, unsigned flags, uint64_t *id);
int kernel_ptable_end_coalition(KernelProcessTable *table, int32_t pid, uint64_t id, int reap);
int kernel_ptable_name_coalition(KernelProcessTable *table, int32_t pid, uint64_t id, const char *name);
int kernel_ptable_set_coalition_write_limit(KernelProcessTable *table, int32_t pid, uint64_t id, int64_t mib);
uint64_t kernel_ptable_charge_coalition_write(KernelProcessTable *table, uint64_t id, uint64_t bytes);
int kernel_ptable_join_spawn_coalitions(KernelProcessTable *table, int32_t pid,
                                        const KernelDarwinCoalitionMembership *membership);
void kernel_ptable_darwin_boot_salt(KernelProcessTable *table, uint64_t salt[2]);
// The installed Sandbox policy on a caller sending to a resolved process or thread.
int kernel_ptable_darwin_sandbox_signal(KernelProcessTable *table, int32_t caller, const KernelSignalTarget *target);

#endif

#ifndef ELF_RUNTIME_CORE_MOUNT_SPACE_H
#define ELF_RUNTIME_CORE_MOUNT_SPACE_H

// Mount namespaces share a pointer-free store in KernelInstanceShared. Each namespace
// has an independent view of the runtime mounts and keeps the backing of inherited ones.
// A worker attaches its copies to its startup mounts when the namespace generation changes.
// Shared peers and their slaves receive mount events through the same instance lock.
// Every operation returns 0 or a negative Linux errno.

#include "core/fd/files.h"
#include "core/instance/instance_limits.h"

#include <stdint.h>

struct Instance;
struct KernelFiles;

enum { KERNEL_MOUNT_OPTIONS = KERNEL_MOUNT_ROOT_MAX };

typedef struct {
    uint32_t id;        // 0: a free record
    uint32_t type;      // index of its type in the registry (kernel_fs_type_named)
    uint32_t flags;     // KERNEL_MOUNT_* (core/fs/fs.h)
    uint32_t key;       // identity assigned by the filesystem type
    int32_t owner_uid;  // who mounted it (umount by a user other than root)
    uint32_t parent_id; // mountinfo id of the mount containing prefix
    uint64_t bind_node; // stable inode handle for a tmpfs bind
    char prefix[KERNEL_MOUNT_PREFIX]; // as KernelMount.prefix
    unsigned char options[KERNEL_MOUNT_OPTIONS]; // the type's own, parsed
} KernelMountRecord;

typedef struct {
    uint32_t group;   // 0: empty, UINT32_MAX: unbindable, otherwise a shared peer group
    uint32_t id;      // mountinfo id, stable in the namespace
    uint32_t master;  // shared group that propagates into this mount
} KernelMountPeer;

typedef enum { KERNEL_PROP_PRIVATE, KERNEL_PROP_SHARED, KERNEL_PROP_SLAVE, KERNEL_PROP_UNBINDABLE } KernelMountPropagation;

typedef struct KernelMountSpace {
    _Atomic uint32_t lock;       // kernel_ptable_lock_word
    _Atomic uint32_t generation; // moves with every mount and umount
    uint32_t last_id;
    uint32_t last_group;
    uint32_t last_inode;
    uint32_t inode, refs;
    // `refs` counts the file system contexts of live processes that take it; a process that ends
    // gives back none of its own (a host exit runs no guest code). What keeps a namespace is a
    // task in it (KernelPidRecord.mount_ns_inode) or, until it has one, the process that made it,
    // `creator` (kernel_mount_space_process_gone).
    int32_t creator;
    KernelMountRecord records[KERNEL_RUNTIME_MOUNTS];
    KernelMountPeer peers[KERNEL_MOUNT_MAX];
} KernelMountSpace;

// A type of file system mount(2) can make. `mount` checks mount(2)'s `data` (the options
// string), makes what the mount needs in the instance (FUSE: takes the connection of the
// descriptor "fd=" names, in the caller's `files`) and fills in record->key and
// record->options; `unmount` gives that back once umount took the record away (`force`:
// MNT_FORCE, which aborts what is in flight). `attach` builds the file system of a record for the
// process whose file state is `files` (an owned `fs`, its ops and root), which need not be the
// calling task's: a new worker attaches the mounts of the process it becomes before it runs it
// (kernel_mount_space_join); `detach` gives one back once its mount is gone from
// this process (the file system counts its own users, the open files among them, and goes when
// the last one does). A type with `user_mountable` may be mounted by users other than root, when
// its `mount` agrees (core/fs/sys_mount.h).
typedef struct KernelFsType {
    const char *name;
    int user_mountable;
    int nodev; // /proc/filesystems: this type has no block device
    int (*mount)(struct Instance *instance, GuestFdTable *files, const char *source, const char *data,
                 KernelMountRecord *record);
    void (*unmount)(struct Instance *instance, const KernelMountRecord *record, int force);
    int (*attach)(struct Instance *instance, const KernelMountRecord *record, void **fs, const KernelFsOps **ops,
                  KernelFsNode *root, const struct KernelFiles *files);
    void (*detach)(void *fs);
    void (*root_reference)(void *fs, KernelFsNode node, int retain);
    int (*busy)(struct Instance *instance, const KernelMountRecord *record);
    int (*keep_detached)(void *fs, KernelFsNode root);
    // This process's file system of a record a remount changed (kernel_mount_space_remount), as it
    // next brings its view up to date (kernel_files_sync). Optional.
    void (*reconfigure)(void *fs, const KernelMountRecord *record);
} KernelFsType;

// Formats zeroed memory as an empty table: writes its generation only (core/instance/instance.h, "Zeroed is
// empty").
// Reserve space for one private mount view per HV address space and the
// initial namespace. An application launcher may keep all of them live.
enum { KERNEL_MOUNT_NAMESPACES = 128 };
void kernel_mount_space_format(KernelMountSpace *space);
uint32_t kernel_mount_space_inode(const KernelFiles *files);
int kernel_mount_space_clone(struct KernelFiles *files, struct Instance *instance);
// The namespace `files` is in, as another worker of the instance finds it (an exec record's or a
// fork's handoff, core/task/exec_record.h): its place in the instance's table (0: the first) and
// its inode, which says that the place still holds it.
uint32_t kernel_mount_space_index(const struct KernelFiles *files, uint32_t *inode);
// In a new worker, before it adopts descriptors or a working directory: `files` joins the namespace
// at `index` (a hold of its own), if it is still the one of `inode`, and attaches its mounts
// (kernel_files_sync). 0, or -ESTALE when that namespace is gone.
int kernel_mount_space_join(struct KernelFiles *files, struct Instance *instance, uint32_t index, uint32_t inode);
void kernel_mount_space_retain(KernelFsContext *files);
void kernel_mount_space_release(KernelFsContext *files);
// Process `pid` ended (core/instance/instance_local.c, release_process): each namespace but the
// first that no other live task is in, and that no other live process made, goes, as Linux's
// exit_task_namespaces puts the last reference of a namespace nobody is in.
void kernel_mount_space_process_gone(struct Instance *instance, int32_t pid);

// The registry: the type `name` names ("fuse" and "fuse.SUBTYPE" are one), or NULL.
const KernelFsType *kernel_fs_type_named(const char *name, uint32_t *index);
const KernelFsType *kernel_fs_type_at(uint32_t index);
// Publicly registered mount(2) types; excludes internal bind-record types.
const KernelFsType *kernel_fs_registered_type_at(uint32_t index);

// Records an immutable directory by its originating mount and path in that filesystem.
int kernel_mount_bind_record(KernelMountRecord *record, const KernelPath *source);
int kernel_mount_space_has_namespaces(struct Instance *instance);
void kernel_mount_bind_cancel(struct Instance *instance, const KernelMountRecord *record);
// Gives mount `id` the flags KERNEL_MOUNT_* (mount(MS_REMOUNT)), and, unless `options` is NULL, the
// `size` bytes of `options` as its file system's options (a procfs's, core/fs/proc_mount.c); with
// `bind`, only a bind mount's (MS_REMOUNT | MS_BIND), and a host directory's bind stays read-only
// (EROFS). 0, -EINVAL or -EROFS.
int kernel_mount_space_remount(struct Instance *instance, uint32_t id, unsigned flags, int bind, const void *options,
                               size_t size);

// Adds a record (prefix, type, flags, key, owner_uid and options set; id is chosen). Returns the
// id, -EBUSY when something is mounted at that prefix already, -ENOSPC when the table is full.
int64_t kernel_mount_space_add(struct Instance *instance, const KernelMountRecord *record);
int64_t kernel_mount_space_add_at(struct Instance *instance, const KernelMountRecord *record,
                                  const KernelMount *parent);
int kernel_mount_space_propagation(struct Instance *instance, const KernelFiles *files, const KernelMount *target,
                                   int recursive, KernelMountPropagation propagation);
void kernel_mount_space_peers(struct Instance *instance, const KernelFiles *files, KernelMountPeer *peers);
enum { KERNEL_MOUNTNS_INODE = 4026531840u, KERNEL_MOUNTNS_DYNAMIC_INODE = 4026831840u, KERNEL_RUNTIME_MOUNT_ID_BASE = 65536u };
// Removes only the matching mount ID at expected->prefix and propagates the event. Detach includes its subtree.
int kernel_mount_space_remove(struct Instance *instance, const KernelMountRecord *expected, int detach, int force);
// The record mounted at `prefix`: 0 or -EINVAL.
int kernel_mount_space_find(struct Instance *instance, const char *prefix, KernelMountRecord *out);
// Some record of the table, when it has any (a snapshot refuses then): 0 or -ENOENT.
int kernel_mount_space_any(struct Instance *instance, KernelMountRecord *out);

// Brings `files` up to date with the instance's mount namespace: attaches the records it has not
// seen, and takes away the mounts whose records are gone. Cheap when nothing changed. Nothing
// under KSYS_LOCK_PATH, which may not change the table.
void kernel_files_sync(struct KernelFiles *files, struct Instance *instance);

// Whether calls that hold `files` only for reading (KSYS_LOCK_PATH) may resolve paths in it: it is
// up to date with the instance's mount namespace (`instance` NULL: it has none), which such a call
// may not bring it to (kernel_files_sync). Which file systems a call may use so is decided by each
// mount the call reaches (kernel_files_may_use, core/fd/files.h), not here.
int kernel_files_current(const KernelFiles *files, struct Instance *instance);

#endif

#ifndef ELF_RUNTIME_CORE_MOUNT_SPACE_H
#define ELF_RUNTIME_CORE_MOUNT_SPACE_H

// The instance's mount namespace (refactor/12-fuse.md, section 5).
//
// Linux shares one mount table among every process of a namespace: a mount one process makes
// is seen by all, also by those that existed before it. A process's KernelFiles (core/fd/files.h)
// holds the mounts the worker made at start, which every process of an instance has alike, and
// the mounts made at run time come from this table, which belongs to the instance
// (KSCOPE_INSTANCE, in KernelInstanceShared). It is plain memory without pointers; a snapshot
// refuses while it holds a record (core/snapshot/snapshot.c). A process builds its own file system objects
// from the records
// (KernelFsType.attach) whenever the table's generation moved since it last looked
// (kernel_files_sync).
//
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
    uint32_t key;       // the type's own: the FUSE connection's channel
    int32_t owner_uid;  // who mounted it (umount by a user other than root)
    uint32_t reserved;
    char prefix[64];    // as KernelMount.prefix
    unsigned char options[KERNEL_MOUNT_OPTIONS]; // the type's own, parsed
} KernelMountRecord;

typedef struct {
    uint32_t group;   // 0: empty, UINT32_MAX: unbindable, otherwise a shared peer group
    uint32_t id;      // mountinfo id, stable in the namespace
} KernelMountPeer;

typedef enum { KERNEL_PROP_PRIVATE, KERNEL_PROP_SHARED, KERNEL_PROP_UNBINDABLE } KernelMountPropagation;

typedef struct KernelMountSpace {
    _Atomic uint32_t lock;       // kernel_ptable_lock_word
    _Atomic uint32_t generation; // moves with every mount and umount
    uint32_t last_id;
    uint32_t last_group;
    KernelMountRecord records[KERNEL_RUNTIME_MOUNTS];
    KernelMountPeer peers[KERNEL_MOUNT_MAX];
} KernelMountSpace;

// A type of file system mount(2) can make. `mount` checks mount(2)'s `data` (the options
// string), makes what the mount needs in the instance (FUSE: takes the connection of the
// descriptor "fd=" names, in the caller's `files`) and fills in record->key and
// record->options; `unmount` gives that back once umount took the record away (`force`:
// MNT_FORCE, which aborts what is in flight). `attach` builds this process's file system for a
// record (an owned `fs`, its ops and root); `detach` gives one back once its mount is gone from
// this process (the file system counts its own users, the open files among them, and goes when
// the last one does). A type with `user_mountable` may be mounted by users other than root, when
// its `mount` agrees (core/fs/sys_mount.h).
typedef struct KernelFsType {
    const char *name;
    int user_mountable;
    int (*mount)(struct Instance *instance, GuestFdTable *files, const char *source, const char *data,
                 KernelMountRecord *record);
    void (*unmount)(struct Instance *instance, const KernelMountRecord *record, int force);
    int (*attach)(struct Instance *instance, const KernelMountRecord *record, void **fs, const KernelFsOps **ops,
                  KernelFsNode *root);
    void (*detach)(void *fs);
    int (*busy)(struct Instance *instance, const KernelMountRecord *record);
    int (*keep_detached)(void *fs, KernelFsNode root);
} KernelFsType;

// Formats zeroed memory as an empty table: writes its generation only (core/instance/instance.h, "Zeroed is
// empty").
void kernel_mount_space_format(KernelMountSpace *space);

// The registry: the type `name` names ("fuse" and "fuse.SUBTYPE" are one), or NULL.
const KernelFsType *kernel_fs_type_named(const char *name, uint32_t *index);
const KernelFsType *kernel_fs_type_at(uint32_t index);

// Records an immutable directory by its originating mount and path in that filesystem.
int kernel_mount_bind_record(KernelMountRecord *record, const KernelPath *source);
int kernel_mount_space_remount_bind(struct Instance *instance, uint32_t id, unsigned flags);

// Adds a record (prefix, type, flags, key, owner_uid and options set; id is chosen). Returns the
// id, -EBUSY when something is mounted at that prefix already, -ENOSPC when the table is full.
int64_t kernel_mount_space_add(struct Instance *instance, const KernelMountRecord *record);
int64_t kernel_mount_space_add_at(struct Instance *instance, const KernelMountRecord *record,
                                  const KernelMount *parent);
int kernel_mount_space_propagation(struct Instance *instance, const KernelFiles *files, const KernelMount *target,
                                   int recursive, KernelMountPropagation propagation);
void kernel_mount_space_groups(struct Instance *instance, const KernelFiles *files, uint32_t *groups);
enum { KERNEL_MOUNTNS_INODE = 4026531840u, KERNEL_RUNTIME_MOUNT_ID_BASE = 65536u };
// Removes the record mounted at `prefix` and copies it to `out`: 0 or -EINVAL (nothing mounted there).
int kernel_mount_space_remove(struct Instance *instance, const char *prefix, KernelMountRecord *out);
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

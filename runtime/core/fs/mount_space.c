// The instance's mount namespace (core/fs/mount_space.h).

#include "core/fs/mount_space.h"
#include "core/instance/record.h"
#include "core/fd/files.h"
#include "core/linux_errno.h"
#include "core/event/kernel_lock.h"
#include "core/task/task.h"
#include "core/task/sys_task.h"
#include "core/fs/fuse/fusefs.h"
#include "core/fs/binfmt_misc.h"
#include "core/fs/cgroup.h"
#include "core/fs/indexfs.h"
#include "core/fs/overlayfs.h"
#include "core/fs/tmpfs.h"
#include "core/fs/power.h"
#include "core/fs/kernfs.h"
#include "core/instance/instance.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

// ---- The registry -------------------------------------------------------------------------------

// A bind has no filesystem of its own, and cannot be selected as a filesystem type by name.
static const KernelFsType bind_type;
static void unmount_tmp_bind(Instance *instance, const KernelMountRecord *record, int force) {
    (void)force;
    kernel_tmpfs_release_bind(instance, record->key, record->bind_node);
}
static const KernelFsType tmp_bind_type = {
    .unmount = unmount_tmp_bind,
    .root_reference = kernel_tmpfs_bind_reference,
};
static const KernelFsType *const types[] = {&kernel_fuse_fs_type, &kernel_binfmt_fs_type, &kernel_tmpfs_type,
                                             &kernel_proc_fs_type,
                                             &kernel_debugfs_type, &kernel_cgroup_fs_type, &kernel_cgroup2_fs_type,
                                             &kernel_cpuset_fs_type,
                                             &kernel_tracefs_type, &bind_type, &tmp_bind_type, &kernel_fuse_bind_type};
enum { TYPE_COUNT = sizeof(types) / sizeof(types[0]), BIND_TYPE = TYPE_COUNT - 3,
       TMP_BIND_TYPE = TYPE_COUNT - 2, FUSE_BIND_TYPE = TYPE_COUNT - 1 };

const KernelFsType *kernel_fs_type_named(const char *name, uint32_t *index) {
    for (uint32_t i = 0; i < BIND_TYPE; ++i) {
        size_t length = strlen(types[i]->name);
        // "fuse.SUBTYPE" is fuse, as Linux registers "fuse" and reads the subtype from the name.
        if (!strncmp(name, types[i]->name, length) && (!name[length] || (name[length] == '.' && name[length + 1]))) {
            if (index) *index = i;
            return types[i];
        }
    }
    return NULL;
}

const KernelFsType *kernel_fs_type_at(uint32_t index) { return index < TYPE_COUNT ? types[index] : NULL; }

const KernelFsType *kernel_fs_registered_type_at(uint32_t index) {
    return index < BIND_TYPE ? types[index] : NULL;
}

// Whether the directory `source` names, in an overlay the process started with (or a bind of one),
// keeps its path (kernel_overlayfs_directory_fixed): 0, or -EOPNOTSUPP for one that may move.
static int overlay_fixed(const KernelPath *source) {
    const KernelMount *mount = source->mount;
    if (mount->runtime_id && !mount->bind_origin) return -LINUX_EOPNOTSUPP;
    KernelOpened opened = {0};
    KernelFsNode node;
    int error = mount->ops->open(mount->fs, source->node, source->rest, KOPEN_PATH | KOPEN_DIRECTORY, 0, NULL,
                                 &opened);
    if (!error) error = mount->ops->node_of(mount->fs, &opened.resource, &node);
    kernel_opened_release(&opened);
    if (error) return error;
    int fixed = kernel_overlayfs_directory_fixed(mount->fs, node);
    if (mount->ops->node_release) mount->ops->node_release(mount->fs, node);
    return fixed ? 0 : -LINUX_EOPNOTSUPP;
}

int kernel_mount_bind_record(KernelMountRecord *record, const KernelPath *source) {
    const KernelMount *mount = source->mount;
    int tmpfs = mount->ops == &kernel_tmpfs_ops;
    if (mount->type == &kernel_fuse_fs_type || mount->type == &kernel_fuse_bind_type) {
        // The FUSE root is a superblock shared by every bind. Subdirectory
        // binds need a separately held FUSE inode and are handled later.
        if (*source->rest || source->node.handle) return -LINUX_EOPNOTSUPP;
        record->type = FUSE_BIND_TYPE;
        return kernel_fuse_bind_record(mount, record);
    }
    // Other workers attach the bind by the directory's path in its mount (attach_bind): only where
    // that path cannot change, an immutable directory or an overlay's directory of a lower layer.
    if (mount->ops == &kernel_overlayfs_ops) {
        int error = overlay_fixed(source);
        if (error) return error;
    } else if (!tmpfs && ((mount->runtime_id && !mount->bind_origin) ||
                          (mount->ops != &kernel_indexfs_ops && mount->ops != &kernel_indexfs_serial_ops))) {
        return -LINUX_EOPNOTSUPP;
    }
    int error = mount->ops->describe(mount->fs, source->node, (char *)record->options, sizeof(record->options));
    if (error) return error;
    size_t length = strlen((char *)record->options), rest = strlen(source->rest);
    if (rest) {
        if (length > 1) {
            if (length + 1 >= sizeof(record->options)) return -LINUX_ENAMETOOLONG;
            record->options[length++] = '/';
        }
        if (rest >= sizeof(record->options) - length) return -LINUX_ENAMETOOLONG;
        memcpy(record->options + length, source->rest, rest + 1);
    }
    record->flags = mount->flags;
    if (tmpfs) {
        record->type = TMP_BIND_TYPE;
        return kernel_tmpfs_bind(mount->fs, source->node, source->rest, &record->key, &record->bind_node);
    }
    record->type = BIND_TYPE;
    record->key = mount->bind_origin ? mount->bind_origin : mount->mountinfo_id;
    return 0;
}

void kernel_mount_bind_cancel(Instance *instance, const KernelMountRecord *record) {
    if (record->type == TMP_BIND_TYPE) unmount_tmp_bind(instance, record, 0);
    if (record->type == FUSE_BIND_TYPE) kernel_fuse_bind_type.unmount(instance, record, 0);
}

// ---- The table ----------------------------------------------------------------------------------

void kernel_mount_space_format(KernelMountSpace *space) {
    // Generation 0 is what a process that never looked has seen.
    atomic_store(&space->generation, 1);
    space->inode = KERNEL_MOUNTNS_INODE;
    space->last_inode = KERNEL_MOUNTNS_DYNAMIC_INODE;
}

static int lock(struct Instance *instance) {
    if (!instance || !instance->mounts || !instance->processes) return -LINUX_ENODEV;
    kernel_ptable_lock_word(instance->processes, &instance->mounts->lock);
    return 0;
}

static void unlock(struct Instance *instance) { kernel_ptable_unlock_word(&instance->mounts->lock); }

static KernelMountSpace *space_of(Instance *instance, const KernelFiles *files) {
    return files && files->fs->mount_space ? files->fs->mount_space : instance->mounts;
}

uint32_t kernel_mount_space_inode(const KernelFiles *files) {
    return files && files->fs && files->fs->mount_space ? files->fs->mount_space->inode : KERNEL_MOUNTNS_INODE;
}

static KernelMountSpace *caller_space(Instance *instance) {
    KernelTask *task = kernel_current;
    return space_of(instance, task && task->process->instance == instance ? kernel_task_files(task) : NULL);
}

static KernelMountRecord *record_at(KernelMountSpace *space, const char *prefix) {
    for (unsigned i = 0; i < KERNEL_RUNTIME_MOUNTS; ++i)
        if (space->records[i].id && !strcmp(space->records[i].prefix, prefix)) return &space->records[i];
    return NULL;
}

static KernelMountRecord *free_record(KernelMountSpace *space) {
    for (unsigned i = 0; i < KERNEL_RUNTIME_MOUNTS; ++i)
        if (!space->records[i].id) return &space->records[i];
    return NULL;
}

static KernelMountPeer *peer_at(KernelMountSpace *space, uint32_t id) {
    for (unsigned i = 0; i < KERNEL_MOUNT_MAX; ++i) {
        KernelMountPeer *entry = &space->peers[i];
        if (entry->id == id) return entry;
    }
    return NULL;
}

static KernelMountPeer *free_peer(KernelMountSpace *space) { return peer_at(space, 0); }

static uint32_t shared_group(const KernelMountPeer *peer) {
    return peer && peer->group != UINT32_MAX ? peer->group : 0;
}

static uint32_t next_group(Instance *instance) {
    uint32_t group;
    do { group = ++instance->mounts->last_group; } while (group == 0 || group == UINT32_MAX);
    return group;
}

static int group_exists(Instance *instance, uint32_t group) {
    for (unsigned n = 0; n < KERNEL_MOUNT_NAMESPACES; ++n) {
        const KernelMountSpace *space = &instance->mounts[n];
        if (!space->inode) continue;
        for (unsigned i = 0; i < KERNEL_MOUNT_MAX; ++i)
            if (space->peers[i].group == group) return 1;
    }
    return 0;
}

static void reparent_slaves(Instance *instance, uint32_t group, uint32_t master) {
    if (!group || group_exists(instance, group)) return;
    for (unsigned n = 0; n < KERNEL_MOUNT_NAMESPACES; ++n) {
        KernelMountSpace *space = &instance->mounts[n];
        if (!space->inode) continue;
        for (unsigned i = 0; i < KERNEL_MOUNT_MAX; ++i) {
            KernelMountPeer *peer = &space->peers[i];
            if (peer->master != group) continue;
            peer->master = master;
            if (!peer->master && !peer->group) *peer = (KernelMountPeer){0};
        }
    }
}

static void assign_peer(Instance *instance, KernelMountPeer *peer, uint32_t id, KernelMountPropagation propagation) {
    uint32_t group = shared_group(peer);
    uint32_t master = peer->master;
    if (propagation == KERNEL_PROP_SHARED) {
        peer->id = id;
        if (!group) peer->group = next_group(instance);
        return;
    }
    *peer = (KernelMountPeer){0};
    if (propagation == KERNEL_PROP_UNBINDABLE) {
        *peer = (KernelMountPeer){.id = id, .group = UINT32_MAX};
    } else if (propagation == KERNEL_PROP_SLAVE) {
        uint32_t new_master = group && group_exists(instance, group) ? group : master;
        if (new_master) *peer = (KernelMountPeer){.id = id, .master = new_master};
    }
    reparent_slaves(instance, group, master);
}

void kernel_mount_space_peers(Instance *instance, const KernelFiles *files, KernelMountPeer *peers) {
    unsigned count = files->fs->mount_count;
    memset(peers, 0, count * sizeof(*peers));
    if (lock(instance)) return;
    KernelMountSpace *space = space_of(instance, files);
    for (unsigned i = 0; i < count; ++i) {
        KernelMountPeer *peer = peer_at(space, files->fs->mounts[i].mountinfo_id);
        if (peer) peers[i] = *peer;
    }
    unlock(instance);
}

int kernel_mount_space_propagation(Instance *instance, const KernelFiles *files, const KernelMount *target,
                                   int recursive, KernelMountPropagation propagation) {
    int error = lock(instance);
    if (error) return error;
    KernelMountSpace *space = space_of(instance, files);
    const KernelMount *selected[KERNEL_MOUNT_MAX];
    unsigned count = 0, needed = 0, available = 0;
    for (unsigned i = 0; i < KERNEL_MOUNT_MAX; ++i) available += !space->peers[i].id;
    for (unsigned i = 0; i < files->fs->mount_count; ++i) {
        const KernelMount *mount = &files->fs->mounts[i];
        if (mount->detached || (mount != target && (!recursive || !kernel_path_below(mount->prefix, target->prefix))))
            continue;
        if (mount->runtime_id) {
            const KernelMountRecord *record = record_at(space, mount->prefix);
            if (!record || record->id != mount->runtime_id) continue;
        }
        selected[count++] = mount;
        needed += !peer_at(space, mount->mountinfo_id);
    }
    int creates_peer = propagation == KERNEL_PROP_SHARED || propagation == KERNEL_PROP_UNBINDABLE;
    if (creates_peer && needed > available) error = -LINUX_ENOSPC;
    for (unsigned i = 0; !error && i < count; ++i) {
        const KernelMount *mount = selected[i];
        KernelMountPeer *peer = peer_at(space, mount->mountinfo_id);
        if (!peer && creates_peer) peer = free_peer(space);
        if (peer) assign_peer(instance, peer, mount->mountinfo_id, propagation);
    }
    unlock(instance);
    return error;
}

// Walk the peer group or master chain of the same mount in another namespace.
static int receives(Instance *instance, const KernelMountPeer *peer, uint32_t group, uint32_t parent_id) {
    if (!peer || !group) return 0;
    if (shared_group(peer) == group) return 1;
    uint32_t master = peer->master;
    for (unsigned depth = 0; master && depth < KERNEL_MOUNT_NAMESPACES; ++depth) {
        if (master == group) return 1;
        uint32_t next = 0;
        for (unsigned n = 0; n < KERNEL_MOUNT_NAMESPACES && !next; ++n) {
            KernelMountPeer *candidate = peer_at(&instance->mounts[n], parent_id);
            if (shared_group(candidate) == master) next = candidate->master;
        }
        master = next;
    }
    return 0;
}

int64_t kernel_mount_space_add_at(Instance *instance, const KernelMountRecord *record, const KernelMount *parent) {
    int error = lock(instance);
    if (error) return error;
    KernelMountSpace *origin = caller_space(instance);
    uint32_t parent_id = parent ? parent->mountinfo_id : 0;
    uint32_t group = parent ? shared_group(peer_at(origin, parent_id)) : 0;
    KernelMountRecord *slots[KERNEL_MOUNT_NAMESPACES] = {0};
    for (unsigned n = 0; !error && n < KERNEL_MOUNT_NAMESPACES; ++n) {
        KernelMountSpace *space = &instance->mounts[n];
        if (!space->inode) continue;
        if (space != origin && !receives(instance, peer_at(space, parent_id), group, parent_id)) continue;
        slots[n] = free_record(space);
        if (record_at(space, record->prefix)) error = -LINUX_EBUSY;
        else if (!slots[n] || (group && !free_peer(space))) error = -LINUX_ENOSPC;
    }
    if (error) {
        unlock(instance);
        return error;
    }
    uint32_t id = ++instance->mounts->last_id;
    if (!id) id = ++instance->mounts->last_id;
    uint32_t child_group = group ? next_group(instance) : 0;
    for (unsigned n = 0; n < KERNEL_MOUNT_NAMESPACES; ++n) {
        if (!slots[n]) continue;
        KernelMountSpace *space = &instance->mounts[n];
        *slots[n] = *record;
        slots[n]->id = id;
        slots[n]->parent_id = parent_id;
        if (child_group) {
            int shared = shared_group(peer_at(space, parent_id)) == group;
            *free_peer(space) = (KernelMountPeer){.id = KERNEL_RUNTIME_MOUNT_ID_BASE + id,
                                                  .group = shared ? child_group : 0,
                                                  .master = shared ? 0 : child_group};
        }
        atomic_fetch_add_explicit(&space->generation, 1, memory_order_release);
    }
    unlock(instance);
    return id;
}

int kernel_mount_space_remount_bind(Instance *instance, uint32_t id, unsigned flags) {
    int error = lock(instance);
    if (error) return error;
    KernelMountSpace *space = caller_space(instance);
    error = -LINUX_EINVAL;
    for (unsigned i = 0; i < KERNEL_RUNTIME_MOUNTS; ++i) {
        KernelMountRecord *record = &space->records[i];
        if (record->id != id || (record->type != BIND_TYPE && record->type != TMP_BIND_TYPE &&
                                record->type != FUSE_BIND_TYPE)) continue;
        if (record->type == BIND_TYPE && !(flags & KERNEL_MOUNT_READ_ONLY)) {
            error = -LINUX_EROFS;
            break;
        }
        record->flags = flags;
        atomic_fetch_add_explicit(&space->generation, 1, memory_order_release);
        error = 0;
        break;
    }
    unlock(instance);
    return error;
}

int kernel_mount_space_remount(Instance *instance, uint32_t id, uint32_t type, unsigned flags, const void *options,
                               size_t size) {
    if (size > KERNEL_MOUNT_OPTIONS) return -LINUX_EINVAL;
    int error = lock(instance);
    if (error) return error;
    KernelMountSpace *space = caller_space(instance);
    error = -LINUX_EINVAL;
    for (unsigned i = 0; i < KERNEL_RUNTIME_MOUNTS; ++i) {
        KernelMountRecord *record = &space->records[i];
        if (record->id != id || record->type != type) continue;
        record->flags = flags;
        memcpy(record->options, options, size);
        atomic_fetch_add_explicit(&space->generation, 1, memory_order_release);
        error = 0;
        break;
    }
    unlock(instance);
    return error;
}

int64_t kernel_mount_space_add(Instance *instance, const KernelMountRecord *record) {
    return kernel_mount_space_add_at(instance, record, NULL);
}

static void unmount_if_last(Instance *instance, const KernelMountRecord *removed, int force) {
    for (unsigned n = 0; n < KERNEL_MOUNT_NAMESPACES; ++n) {
        KernelMountSpace *space = &instance->mounts[n];
        if (!space->inode) continue;
        KernelMountRecord *other = record_at(space, removed->prefix);
        if (other && other->id == removed->id) return;
    }
    const KernelFsType *type = kernel_fs_type_at(removed->type);
    if (type && type->unmount) type->unmount(instance, removed, force);
}

static KernelMountRecord *submount(KernelMountSpace *space, const char *prefix) {
    KernelMountRecord *deepest = NULL;
    for (unsigned i = 0; i < KERNEL_RUNTIME_MOUNTS; ++i) {
        KernelMountRecord *record = &space->records[i];
        if (!record->id) continue;
        const char *sub = kernel_path_below(record->prefix, prefix);
        if (sub && *sub && (!deepest || strlen(record->prefix) > strlen(deepest->prefix))) deepest = record;
    }
    return deepest;
}

static void remove_mount(Instance *instance, KernelMountSpace *space, KernelMountRecord *record, int force) {
    KernelMountRecord removed = *record;
    KernelMountPeer *peer = peer_at(space, KERNEL_RUNTIME_MOUNT_ID_BASE + removed.id);
    if (peer) assign_peer(instance, peer, peer->id, KERNEL_PROP_PRIVATE);
    memset(record, 0, sizeof(*record));
    atomic_fetch_add_explicit(&space->generation, 1, memory_order_release);
    unmount_if_last(instance, &removed, force);
}

int kernel_mount_space_remove(Instance *instance, const KernelMountRecord *expected, int detach, int force) {
    const char *prefix = expected->prefix;
    int error = lock(instance);
    if (error) return error;
    KernelMountSpace *origin = caller_space(instance);
    KernelMountRecord *record = record_at(origin, prefix);
    if (!record || record->id != expected->id) error = -LINUX_EINVAL;
    else if (!detach && submount(origin, prefix)) error = -LINUX_EBUSY;
    if (error) {
        unlock(instance);
        return error;
    }
    uint32_t id = record->id, parent = record->parent_id;
    uint32_t group = parent ? shared_group(peer_at(origin, parent)) : 0;
    for (unsigned n = 0; n < KERNEL_MOUNT_NAMESPACES; ++n) {
        KernelMountSpace *space = &instance->mounts[n];
        if (!space->inode) continue;
        if (space != origin && !receives(instance, peer_at(space, parent), group, parent)) continue;
        KernelMountRecord *other = record_at(space, prefix);
        if (!other || other->id != id) continue;
        KernelMountRecord *child = submount(space, prefix);
        if (child && !detach) continue;
        for (; child; child = submount(space, prefix)) remove_mount(instance, space, child, 0);
        remove_mount(instance, space, other, force);
    }
    unlock(instance);
    return 0;
}

int kernel_mount_space_find(Instance *instance, const char *prefix, KernelMountRecord *out) {
    int error = lock(instance);
    if (error) return error;
    KernelMountRecord *record = record_at(caller_space(instance), prefix);
    if (record) *out = *record;
    unlock(instance);
    return record ? 0 : -LINUX_EINVAL;
}

int kernel_mount_space_any(Instance *instance, KernelMountRecord *out) {
    if (lock(instance)) return -LINUX_ENOENT;
    int error = -LINUX_ENOENT;
    for (unsigned n = 0; n < KERNEL_MOUNT_NAMESPACES && error; ++n) {
        KernelMountSpace *space = &instance->mounts[n];
        if (!space->inode) continue;
        for (unsigned i = 0; i < KERNEL_RUNTIME_MOUNTS && error; ++i) {
            if (!space->records[i].id) continue;
            *out = space->records[i];
            error = 0;
        }
    }
    unlock(instance);
    return error;
}

static void put_space(Instance *instance, KernelMountSpace *space) {
    if (!space || --space->refs) return;
    space->inode = 0;
    for (unsigned i = 0; i < KERNEL_MOUNT_MAX; ++i) {
        KernelMountPeer *peer = &space->peers[i];
        if (peer->id) assign_peer(instance, peer, peer->id, KERNEL_PROP_PRIVATE);
    }
    for (unsigned i = 0; i < KERNEL_RUNTIME_MOUNTS; ++i)
        if (space->records[i].id) unmount_if_last(instance, &space->records[i], 0);
}

void kernel_mount_space_retain(KernelFsContext *files) {
    if (!files->mount_space) return;
    Instance *instance = files->mount_instance;
    lock(instance);
    ++files->mount_space->refs;
    unlock(instance);
}

void kernel_mount_space_release(KernelFsContext *files) {
    if (!files->mount_space) return;
    Instance *instance = files->mount_instance;
    lock(instance);
    put_space(instance, files->mount_space);
    unlock(instance);
}

void kernel_mount_space_process_gone(Instance *instance, int32_t pid) {
    if (lock(instance)) return;
    uint32_t inodes[KERNEL_MOUNT_NAMESPACES];
    int32_t creators[KERNEL_MOUNT_NAMESPACES];
    unsigned count = 0;
    for (unsigned n = 1; n < KERNEL_MOUNT_NAMESPACES; ++n) {
        if (!instance->mounts[n].inode) continue;
        inodes[count] = instance->mounts[n].inode;
        creators[count++] = instance->mounts[n].creator;
    }
    unlock(instance);
    if (!count) return;
    // The process table's lock is not taken under this one: the namespaces are looked at again.
    uint8_t held[KERNEL_MOUNT_NAMESPACES] = {0};
    kernel_ptable_mountns_held(instance->processes, pid, inodes, creators, count, held);
    if (lock(instance)) return;
    for (unsigned i = 0; i < count; ++i) {
        if (held[i]) continue;
        for (unsigned n = 1; n < KERNEL_MOUNT_NAMESPACES; ++n) {
            KernelMountSpace *space = &instance->mounts[n];
            if (space->inode != inodes[i] || space->creator != creators[i]) continue;
            space->refs = 1; // what the dead held is gone with them
            put_space(instance, space);
        }
    }
    unlock(instance);
}

int kernel_mount_space_clone(KernelFiles *files, Instance *instance) {
    int error = lock(instance);
    if (error) return error;
    KernelMountSpace *source = space_of(instance, files);
    KernelMountSpace *space = NULL;
    for (unsigned n = 1; n < KERNEL_MOUNT_NAMESPACES; ++n) {
        if (instance->mounts[n].inode) continue;
        space = &instance->mounts[n];
        break;
    }
    if (space) {
        memcpy(space->records, source->records, sizeof(space->records));
        memcpy(space->peers, source->peers, sizeof(space->peers));
        atomic_store(&space->generation, atomic_load(&source->generation));
        space->inode = ++instance->mounts->last_inode;
        space->refs = 1;
        space->creator = kernel_current && kernel_current->process ? kernel_current->process->pid : 0;
        put_space(instance, files->fs->mount_space);
        files->fs->mount_instance = instance;
        files->fs->mount_space = space;
    }
    unlock(instance);
    if (!space) {
        record_limit(kernel_current, POOL_MOUNT_NAMESPACES, KERNEL_MOUNT_NAMESPACES,
                     KERNEL_MOUNT_NAMESPACES, 1, -LINUX_ENOSPC);
        return -LINUX_ENOSPC;
    }
    kernel_files_sync(files, instance);
    return 0;
}

uint32_t kernel_mount_space_index(const KernelFiles *files, uint32_t *inode) {
    const KernelFsContext *context = files->fs;
    *inode = kernel_mount_space_inode(files);
    if (!context->mount_space || !context->mount_instance) return 0;
    return (uint32_t)(context->mount_space - context->mount_instance->mounts);
}

int kernel_mount_space_join(KernelFiles *files, Instance *instance, uint32_t index, uint32_t inode) {
    if (index) {
        if (index >= KERNEL_MOUNT_NAMESPACES || lock(instance)) return -LINUX_ESTALE;
        KernelMountSpace *space = &instance->mounts[index];
        int gone = space->inode != inode || !space->refs;
        if (!gone && space != files->fs->mount_space) {
            ++space->refs;
            put_space(instance, files->fs->mount_space);
            files->fs->mount_instance = instance;
            files->fs->mount_space = space;
        }
        unlock(instance);
        if (gone) return -LINUX_ESTALE;
    }
    kernel_files_sync(files, instance);
    return 0;
}

// ---- A process's view ---------------------------------------------------------------------------

int kernel_mount_space_has_namespaces(Instance *instance) {
    if (lock(instance)) return 0;
    int found = 0;
    for (unsigned n = 1; n < KERNEL_MOUNT_NAMESPACES && !found; ++n)
        found = instance->mounts[n].inode != 0;
    unlock(instance);
    return found;
}

// Takes entry `index` out of the table: its file system is given back to its type.
static void remove_entry(KernelFsContext *files, unsigned index) {
    KernelMount *gone = &files->mounts[index];
    if (gone->type && gone->type->root_reference) gone->type->root_reference(gone->fs, gone->root, 0);
    if (gone->type && gone->type->detach) gone->type->detach(gone->fs);
    memmove(gone, gone + 1, (files->mount_count - index - 1) * sizeof(KernelMount));
    --files->mount_count;
    for (unsigned i = 0; i < files->mount_count; ++i) {
        KernelMount *mount = &files->mounts[i];
        if (mount->fallback > gone && mount->fallback <= &files->mounts[files->mount_count]) --mount->fallback;
    }
    if (files->cwd.mount > gone && files->cwd.mount <= &files->mounts[files->mount_count]) --files->cwd.mount;
    if (files->root.mount > gone && files->root.mount <= &files->mounts[files->mount_count]) --files->root.mount;
}

// Gives back the detached mounts that the working directory is not in.
static void purge_detached(KernelFiles *state) {
    KernelFsContext *files = state->fs;
    for (unsigned i = files->mount_count; i-- > 0;) {
        KernelMount *mount = &files->mounts[i];
        if (!mount->detached || files->cwd.mount == mount || files->root.mount == mount) continue;
        if (mount->bind_origin && kernel_files_has_bind_fd(state, mount->mountinfo_id)) continue;
        if (mount->type && mount->type->keep_detached && mount->type->keep_detached(mount->fs, mount->root)) continue;
        remove_entry(files, i);
    }
}

static const KernelMountRecord *seen(const KernelMountRecord *records, uint32_t id) {
    for (unsigned i = 0; i < KERNEL_RUNTIME_MOUNTS; ++i)
        if (records[i].id == id) return &records[i];
    return NULL;
}

static int attached(const KernelFsContext *files, uint32_t id) {
    for (unsigned i = 0; i < files->mount_count; ++i)
        if (files->mounts[i].runtime_id == id && !files->mounts[i].detached) return 1;
    return 0;
}

static int attach_bind(const KernelFsContext *files, const KernelMountRecord *record, void **fs,
                       const KernelFsOps **ops, KernelFsNode *root) {
    for (unsigned i = 0; i < files->mount_count; ++i) {
        const KernelMount *source = &files->mounts[i];
        if (source->runtime_id || source->mountinfo_id != record->key) continue;
        KernelOpened opened = {0};
        const char *path = (const char *)record->options + 1;
        int error = source->ops->open(source->fs, source->root, path, KOPEN_PATH | KOPEN_DIRECTORY, 0, NULL, &opened);
        if (!error) error = source->ops->node_of(source->fs, &opened.resource, root);
        kernel_opened_release(&opened);
        if (error) return error;
        *ops = source->ops;
        *fs = source->fs;
        return 0;
    }
    return -LINUX_ENOENT;
}

int kernel_files_current(const KernelFiles *state, struct Instance *instance) {
    return !instance || !instance->mounts || !instance->processes ||
           atomic_load_explicit(&space_of(instance, state)->generation, memory_order_acquire) == state->fs->space_seen;
}

void kernel_files_sync(KernelFiles *state, struct Instance *instance) {
    KernelFsContext *files = state->fs;
    if (!instance || !instance->mounts || !instance->processes) return;
    KernelMountSpace *space = space_of(instance, state);
    if (atomic_load_explicit(&space->generation, memory_order_acquire) == files->space_seen) {
        if (!kernel_lock_files_shared(kernel_current)) purge_detached(state);
        return;
    }
    // A call that holds the table only for reading (KSYS_LOCK_PATH) resolves in it as it is: the
    // dispatcher let it run so only when the table was up to date as it began (kernel_files_current),
    // so it ends as if before the change.
    if (kernel_lock_files_shared(kernel_current)) return;
    // A copy of the table, off the stack (KERNEL_RUNTIME_MOUNTS records of some 300 bytes each).
    KernelMountRecord *records = malloc(sizeof(space->records));
    if (!records) return; // the next change of the table tries again
    lock(instance);
    memcpy(records, space->records, sizeof(space->records));
    uint32_t generation = atomic_load_explicit(&space->generation, memory_order_relaxed);
    unlock(instance);

    // Mounts whose records are gone: no path leads into them any more. The working directory may
    // still be in one, which then stays until it moves (as a lazy unmount leaves it).
    for (unsigned i = 0; i < files->mount_count; ++i) {
        KernelMount *mount = &files->mounts[i];
        if (!mount->runtime_id || mount->detached) continue;
        const KernelMountRecord *record = seen(records, mount->runtime_id);
        if (record) {
            mount->flags = record->flags;
            if (mount->type && mount->type->reconfigure) mount->type->reconfigure(mount->fs, record);
        } else {
            mount->detached = 1;
        }
    }
    purge_detached(state);

    for (unsigned i = 0; i < KERNEL_RUNTIME_MOUNTS; ++i) {
        const KernelMountRecord *record = &records[i];
        if (!record->id || attached(files, record->id)) continue;
        const KernelFsType *type = kernel_fs_type_at(record->type);
        void *fs = NULL;
        const KernelFsOps *ops = NULL;
        KernelFsNode root = {0};
        // A record this process cannot attach is left out of its view, as the mounts of another
        // namespace are; the next change of the table tries again.
        if (!type) continue;
        int error;
        if (type == &tmp_bind_type) {
            ops = &kernel_tmpfs_ops;
            error = kernel_tmpfs_attach_bind(instance, record->key, record->bind_node, &fs, &root);
        } else if (type == &bind_type) {
            error = attach_bind(files, record, &fs, &ops, &root);
        } else {
            error = type->attach(instance, record, &fs, &ops, &root, state);
        }
        if (error) continue;
        KernelMount *mount = kernel_files_mount(state, record->prefix, ops, fs, root, record->flags);
        if (!mount) {
            if (type->root_reference) type->root_reference(fs, root, 0);
            if (type->detach) type->detach(fs);
            continue;
        }
        mount->runtime_id = record->id;
        mount->mountinfo_id = KERNEL_RUNTIME_MOUNT_ID_BASE + record->id;
        mount->type = type;
        if (type == &bind_type || type == &tmp_bind_type) {
            mount->bind_origin = type == &tmp_bind_type ? mount->mountinfo_id : record->key;
            strcpy(mount->bind_root, (const char *)record->options);
        }
    }
    files->space_seen = generation;
    free(records);
}

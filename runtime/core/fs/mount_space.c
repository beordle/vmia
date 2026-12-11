// The instance's mount namespace (core/fs/mount_space.h).

#include "core/fs/mount_space.h"
#include "core/fd/files.h"
#include "core/linux_errno.h"
#include "core/event/kernel_lock.h"
#include "core/task/task.h"
#include "core/fs/fuse/fusefs.h"
#include "core/fs/binfmt_misc.h"
#include "core/fs/indexfs.h"
#include "core/fs/tmpfs.h"
#include "core/instance/instance.h"

#include <stdatomic.h>
#include <string.h>

// ---- The registry -------------------------------------------------------------------------------

// A bind has no filesystem of its own, and cannot be selected as a filesystem type by name.
static const KernelFsType bind_type;
static const KernelFsType *const types[] = {&kernel_fuse_fs_type, &kernel_binfmt_fs_type, &kernel_tmpfs_type, &bind_type};
enum { TYPE_COUNT = sizeof(types) / sizeof(types[0]), BIND_TYPE = TYPE_COUNT - 1 };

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

int kernel_mount_bind_record(KernelMountRecord *record, const KernelPath *source) {
    const KernelMount *mount = source->mount;
    if ((mount->runtime_id && !mount->bind_origin) ||
        (mount->ops != &kernel_indexfs_ops && mount->ops != &kernel_indexfs_serial_ops))
        return -LINUX_EOPNOTSUPP;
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
    record->type = BIND_TYPE;
    record->key = mount->bind_origin ? mount->bind_origin : mount->mountinfo_id;
    record->flags = mount->flags;
    return 0;
}

// ---- The table ----------------------------------------------------------------------------------

void kernel_mount_space_format(KernelMountSpace *space) {
    // Generation 0 is what a process that never looked has seen.
    atomic_store(&space->generation, 1);
}

static int lock(struct Instance *instance) {
    if (!instance || !instance->mounts || !instance->processes) return -LINUX_ENODEV;
    kernel_ptable_lock_word(instance->processes, &instance->mounts->lock);
    return 0;
}

static void unlock(struct Instance *instance) { kernel_ptable_unlock_word(&instance->mounts->lock); }

static KernelMountRecord *record_at(KernelMountSpace *space, const char *prefix) {
    for (unsigned i = 0; i < KERNEL_RUNTIME_MOUNTS; ++i)
        if (space->records[i].id && !strcmp(space->records[i].prefix, prefix)) return &space->records[i];
    return NULL;
}

static KernelMountPeer *peer_at(KernelMountSpace *space, uint32_t id) {
    for (unsigned i = 0; i < KERNEL_MOUNT_MAX; ++i) {
        KernelMountPeer *entry = &space->peers[i];
        if (entry->group && entry->id == id) return entry;
    }
    return NULL;
}

static KernelMountPeer *free_peer(KernelMountSpace *space) {
    for (unsigned i = 0; i < KERNEL_MOUNT_MAX; ++i)
        if (!space->peers[i].group) return &space->peers[i];
    return NULL;
}

static void assign_peer(KernelMountSpace *space, KernelMountPeer *peer, uint32_t id,
                         KernelMountPropagation propagation) {
    if (propagation == KERNEL_PROP_PRIVATE) {
        *peer = (KernelMountPeer){0};
        return;
    }
    if (propagation == KERNEL_PROP_SHARED && peer->group && peer->group != UINT32_MAX) return;
    uint32_t group = UINT32_MAX;
    if (propagation == KERNEL_PROP_SHARED) {
        do { group = ++space->last_group; } while (group == 0 || group == UINT32_MAX);
    }
    *peer = (KernelMountPeer){.id = id, .group = group};
}

void kernel_mount_space_groups(Instance *instance, const KernelFiles *files, uint32_t *groups) {
    unsigned count = files->fs->mount_count;
    memset(groups, 0, count * sizeof(*groups));
    if (lock(instance)) return;
    for (unsigned i = 0; i < count; ++i) {
        const KernelMount *mount = &files->fs->mounts[i];
        KernelMountPeer *peer = peer_at(instance->mounts, mount->mountinfo_id);
        if (peer) groups[i] = peer->group;
    }
    unlock(instance);
}

int kernel_mount_space_propagation(Instance *instance, const KernelFiles *files, const KernelMount *target,
                                   int recursive, KernelMountPropagation propagation) {
    int error = lock(instance);
    if (error) return error;
    KernelMountSpace *space = instance->mounts;
    const KernelMount *selected[KERNEL_MOUNT_MAX];
    unsigned count = 0, needed = 0, free = 0;
    for (unsigned i = 0; i < KERNEL_MOUNT_MAX; ++i) free += !space->peers[i].group;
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
    if (propagation != KERNEL_PROP_PRIVATE && needed > free) error = -LINUX_ENOSPC;
    for (unsigned i = 0; !error && i < count; ++i) {
        const KernelMount *mount = selected[i];
        KernelMountPeer *peer = peer_at(space, mount->mountinfo_id);
        if (!peer && propagation != KERNEL_PROP_PRIVATE) peer = free_peer(space);
        if (peer) assign_peer(space, peer, mount->mountinfo_id, propagation);
    }
    unlock(instance);
    return error;
}

int64_t kernel_mount_space_add_at(Instance *instance, const KernelMountRecord *record, const KernelMount *parent) {
    int error = lock(instance);
    if (error) return error;
    KernelMountSpace *space = instance->mounts;
    int64_t result = -LINUX_ENOSPC;
    KernelMountPeer *ancestor = parent ? peer_at(space, parent->mountinfo_id) : NULL;
    int shared = ancestor && ancestor->group != UINT32_MAX;
    KernelMountPeer *peer = shared ? free_peer(space) : NULL;
    if (record_at(space, record->prefix)) {
        result = -LINUX_EBUSY;
    } else if (!shared || peer) {
        for (unsigned i = 0; i < KERNEL_RUNTIME_MOUNTS; ++i) {
            if (space->records[i].id) continue;
            space->records[i] = *record;
            space->records[i].id = ++space->last_id ? space->last_id : ++space->last_id;
            result = space->records[i].id;
            if (peer) assign_peer(space, peer, KERNEL_RUNTIME_MOUNT_ID_BASE + (uint32_t)result, KERNEL_PROP_SHARED);
            atomic_fetch_add_explicit(&space->generation, 1, memory_order_release);
            break;
        }
    }
    unlock(instance);
    return result;
}

int kernel_mount_space_remount_bind(Instance *instance, uint32_t id, unsigned flags) {
    int error = lock(instance);
    if (error) return error;
    error = -LINUX_EINVAL;
    for (unsigned i = 0; i < KERNEL_RUNTIME_MOUNTS; ++i) {
        KernelMountRecord *record = &instance->mounts->records[i];
        if (record->id != id || record->type != BIND_TYPE) continue;
        if (!(flags & KERNEL_MOUNT_READ_ONLY)) {
            error = -LINUX_EROFS;
            break;
        }
        record->flags = flags;
        atomic_fetch_add_explicit(&instance->mounts->generation, 1, memory_order_release);
        error = 0;
        break;
    }
    unlock(instance);
    return error;
}

int64_t kernel_mount_space_add(Instance *instance, const KernelMountRecord *record) {
    return kernel_mount_space_add_at(instance, record, NULL);
}

int kernel_mount_space_remove(struct Instance *instance, const char *prefix, KernelMountRecord *out) {
    int error = lock(instance);
    if (error) return error;
    KernelMountRecord *record = record_at(instance->mounts, prefix);
    if (record) {
        *out = *record;
        KernelMountPeer *peer = peer_at(instance->mounts, KERNEL_RUNTIME_MOUNT_ID_BASE + record->id);
        if (peer) *peer = (KernelMountPeer){0};
        memset(record, 0, sizeof(*record));
        atomic_fetch_add_explicit(&instance->mounts->generation, 1, memory_order_release);
    }
    unlock(instance);
    return record ? 0 : -LINUX_EINVAL;
}

int kernel_mount_space_find(struct Instance *instance, const char *prefix, KernelMountRecord *out) {
    int error = lock(instance);
    if (error) return error;
    KernelMountRecord *record = record_at(instance->mounts, prefix);
    if (record) *out = *record;
    unlock(instance);
    return record ? 0 : -LINUX_EINVAL;
}

int kernel_mount_space_any(struct Instance *instance, KernelMountRecord *out) {
    if (lock(instance)) return -LINUX_ENOENT;
    const KernelMountRecord *found = NULL;
    for (unsigned i = 0; i < KERNEL_RUNTIME_MOUNTS && !found; ++i)
        if (instance->mounts->records[i].id) found = &instance->mounts->records[i];
    if (found) *out = *found;
    unlock(instance);
    return found ? 0 : -LINUX_ENOENT;
}

// ---- A process's view ---------------------------------------------------------------------------

// Takes entry `index` out of the table: its file system is given back to its type.
static void remove_entry(KernelFsContext *files, unsigned index) {
    KernelMount *gone = &files->mounts[index];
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
        if (mount->type->keep_detached && mount->type->keep_detached(mount->fs, mount->root)) continue;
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
           atomic_load_explicit(&instance->mounts->generation, memory_order_acquire) == state->fs->space_seen;
}

void kernel_files_sync(KernelFiles *state, struct Instance *instance) {
    KernelFsContext *files = state->fs;
    if (!instance || !instance->mounts || !instance->processes) return;
    KernelMountSpace *space = instance->mounts;
    if (atomic_load_explicit(&space->generation, memory_order_acquire) == files->space_seen) {
        if (!kernel_lock_files_shared(kernel_current)) purge_detached(state);
        return;
    }
    // A call that holds the table only for reading (KSYS_LOCK_PATH) resolves in it as it is: the
    // dispatcher let it run so only when the table was up to date as it began (kernel_files_current),
    // so it ends as if before the change.
    if (kernel_lock_files_shared(kernel_current)) return;
    KernelMountRecord records[KERNEL_RUNTIME_MOUNTS];
    lock(instance);
    memcpy(records, space->records, sizeof(records));
    uint32_t generation = atomic_load_explicit(&space->generation, memory_order_relaxed);
    unlock(instance);

    // Mounts whose records are gone: no path leads into them any more. The working directory may
    // still be in one, which then stays until it moves (as a lazy unmount leaves it).
    for (unsigned i = 0; i < files->mount_count; ++i) {
        KernelMount *mount = &files->mounts[i];
        if (!mount->runtime_id || mount->detached) continue;
        const KernelMountRecord *record = seen(records, mount->runtime_id);
        if (record) mount->flags = record->flags;
        else mount->detached = 1;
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
        int error = type == &bind_type ? attach_bind(files, record, &fs, &ops, &root)
                                      : type->attach(instance, record, &fs, &ops, &root);
        if (error) continue;
        KernelMount *mount = kernel_files_mount(state, record->prefix, ops, fs, root, record->flags);
        if (!mount) {
            if (type->detach) type->detach(fs);
            continue;
        }
        mount->runtime_id = record->id;
        mount->mountinfo_id = KERNEL_RUNTIME_MOUNT_ID_BASE + record->id;
        mount->type = type;
        if (type == &bind_type) {
            mount->bind_origin = record->key;
            strcpy(mount->bind_root, (const char *)record->options);
        }
    }
    files->space_seen = generation;
}

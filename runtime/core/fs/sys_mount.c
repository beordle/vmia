// mount(2) and umount2(2) (core/fs/sys_mount.h).

#include "core/fs/sys_mount.h"
#include "core/fs/kernfs.h"
#include "core/linux_errno.h"
#include "core/instance/instance.h"
#include "core/fs/mount_space.h"
#include "core/fs/tmpfs.h"
#include "core/task/sys_cred.h"
#include "core/task/task.h"

#include <stdlib.h>
#include <string.h>

// Linux's MS_* flags.
enum {
    MS_RDONLY = 1, MS_NOSUID = 2, MS_NODEV = 4, MS_NOEXEC = 8, MS_SYNCHRONOUS = 16, MS_REMOUNT = 32,
    MS_MANDLOCK = 64, MS_DIRSYNC = 128, MS_NOSYMFOLLOW = 256, MS_NOATIME = 1024, MS_NODIRATIME = 2048,
    MS_BIND = 4096, MS_MOVE = 8192, MS_REC = 16384, MS_SILENT = 32768, MS_UNBINDABLE = 1 << 17,
    MS_PRIVATE = 1 << 18, MS_SLAVE = 1 << 19, MS_SHARED = 1 << 20, MS_RELATIME = 1 << 21,
    MS_STRICTATIME = 1 << 24, MS_LAZYTIME = 1 << 25,
    MS_MGC_MASK = (int)0xffff0000u, MS_MGC_VAL = (int)0xc0ed0000u,
};

// Linux's umount2 flags.
enum { MNT_FORCE = 1, MNT_DETACH = 2, MNT_EXPIRE = 4, UMOUNT_NOFOLLOW = 8 };

enum { MOUNT_DATA_MAX = 4096, MOUNT_TYPE_MAX = 64 }; // Linux copies one page of options

static struct Instance *instance_of_caller(void) { return kernel_current->process->instance; }

// The normalized absolute path of mount(2)'s or umount2(2)'s target, which must fit
// KernelMount.prefix.
static int target_of(KernelFiles *files, const GuestMemory *memory, uint64_t address, unsigned flags,
                      KernelPath *path, char *out, size_t cap) {
    // The mount table currently publishes paths in the instance's root coordinates.
    if (files->fs->root.mount || files->fs->root_unavailable) return -LINUX_ENOTSUP;
    char name[KERNEL_PATH_MAX];
    int error = guest_copy_string(memory, address, name, sizeof(name));
    return error ? error : kernel_path_resolve_absolute(files, name, flags, path, out, cap);
}

static unsigned mount_flags(uint64_t flags) {
    unsigned out = 0;
    if (flags & MS_RDONLY) out |= KERNEL_MOUNT_READ_ONLY;
    if (flags & MS_NOSUID) out |= KERNEL_MOUNT_NOSUID;
    if (flags & MS_NODEV) out |= KERNEL_MOUNT_NODEV;
    if (flags & MS_NOEXEC) out |= KERNEL_MOUNT_NOEXEC;
    return out;
}

static int64_t bind_mount(Instance *instance, KernelFiles *files, const GuestMemory *memory,
                          const uint64_t args[6], uint64_t flags) {
    if (!kernel_cred_capable(kernel_cred_current(), KERNEL_CAP_SYS_ADMIN)) return -LINUX_EPERM;
    KernelMountRecord record = {.owner_uid = (int32_t)kernel_cred_current()->euid};
    KernelPath target;
    int error = target_of(files, memory, args[1], KERNEL_PATH_FOLLOW, &target, record.prefix, sizeof(record.prefix));
    if (error) return error;
    const KernelMount *parent = target.mount;
    if (flags & MS_REMOUNT) {
        error = *target.rest || !parent->bind_origin ? -LINUX_EINVAL
                    : kernel_mount_space_remount_bind(instance, parent->runtime_id, mount_flags(flags));
        kernel_path_release(&target);
        if (!error) kernel_files_sync(files, instance);
        return error;
    }
    KernelStat status;
    error = parent->ops->stat ? parent->ops->stat(parent->fs, target.node, target.rest, 0, &status) : -LINUX_ENOENT;
    kernel_path_release(&target);
    if (error) return error < 0 ? error : -LINUX_ENOENT;
    if (kernel_dirent_type(status.mode) != KERNEL_DT_DIR) return -LINUX_ENOTDIR;

    char path[KERNEL_PATH_MAX];
    KernelPath source;
    error = target_of(files, memory, args[0], KERNEL_PATH_FOLLOW, &source, path, sizeof(path));
    if (error) return error;
    uint32_t groups[KERNEL_MOUNT_MAX];
    kernel_mount_space_groups(instance, files, groups);
    if (groups[source.mount - files->fs->mounts] == UINT32_MAX) error = -LINUX_EINVAL;
    for (unsigned i = 0; !error && (flags & MS_REC) && i < files->fs->mount_count; ++i) {
        const KernelMount *mount = &files->fs->mounts[i];
        const char *below = kernel_path_below(mount->prefix, path);
        if (!mount->detached && below && *below) error = -LINUX_EOPNOTSUPP;
    }
    if (!error) {
        error = source.mount->ops->stat ? source.mount->ops->stat(source.mount->fs, source.node, source.rest, 0, &status)
                                        : -LINUX_ENOENT;
        if (error > 0) error = -LINUX_ENOENT;
        if (!error && kernel_dirent_type(status.mode) != KERNEL_DT_DIR) error = -LINUX_ENOTDIR;
    }
    if (!error) error = kernel_mount_bind_record(&record, &source);
    kernel_path_release(&source);
    if (error) return error;
    int64_t id = kernel_mount_space_add_at(instance, &record, parent);
    if (id < 0) return id;
    kernel_files_sync(files, instance);
    return 0;
}

int64_t kernel_sys_mount(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6]) {
    struct Instance *instance = instance_of_caller();
    uint64_t flags = args[3];
    if ((flags & (uint64_t)MS_MGC_MASK) == (uint64_t)(uint32_t)MS_MGC_VAL) flags &= ~(uint64_t)(uint32_t)MS_MGC_MASK;
    uint64_t propagation = flags & (MS_UNBINDABLE | MS_PRIVATE | MS_SLAVE | MS_SHARED);
    if (propagation) {
        if ((propagation & (propagation - 1)) || (flags & ~(propagation | MS_REC | MS_SILENT))) return -LINUX_EINVAL;
        if (!kernel_cred_capable(kernel_cred_current(), KERNEL_CAP_SYS_ADMIN)) return -LINUX_EPERM;
        KernelPath path;
        char prefix[sizeof(((KernelMount *)0)->prefix)];
        int error = target_of(files, memory, args[1], KERNEL_PATH_FOLLOW, &path, prefix, sizeof(prefix));
        if (error) return error;
        // Every group currently has a single member. Making such a mount a slave makes it private.
        KernelMountPropagation kind = propagation == MS_SHARED ? KERNEL_PROP_SHARED
                                   : propagation == MS_UNBINDABLE ? KERNEL_PROP_UNBINDABLE : KERNEL_PROP_PRIVATE;
        error = *path.rest ? -LINUX_EINVAL
                          : kernel_mount_space_propagation(instance, files, path.mount, (flags & MS_REC) != 0, kind);
        kernel_path_release(&path);
        return error;
    }
    if (flags & MS_BIND) return bind_mount(instance, files, memory, args, flags);
    if (flags & (MS_REMOUNT | MS_MOVE)) return -LINUX_EINVAL;
    const uint64_t known = MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC | MS_SYNCHRONOUS | MS_MANDLOCK | MS_DIRSYNC |
                           MS_NOSYMFOLLOW | MS_NOATIME | MS_NODIRATIME | MS_REC | MS_SILENT | MS_RELATIME |
                           MS_STRICTATIME | MS_LAZYTIME;
    if (flags & ~known) return -LINUX_EINVAL;

    char type_name[MOUNT_TYPE_MAX];
    int error = args[2] ? guest_copy_string(memory, args[2], type_name, sizeof(type_name)) : -LINUX_EFAULT;
    if (error) return error == -LINUX_ENAMETOOLONG ? -LINUX_ENODEV : error;
    uint32_t type_index;
    const KernelFsType *type = kernel_fs_type_named(type_name, &type_index);
    if (!type) return -LINUX_ENODEV;
    // Without CAP_SYS_ADMIN only a type users may mount, nosuid and nodev, and theirs to unmount.
    const KernelCredentials *cred = kernel_cred_current();
    int user = !kernel_cred_capable(cred, KERNEL_CAP_SYS_ADMIN);
    if (user && !type->user_mountable) return -LINUX_EPERM;

    KernelMountRecord record = {.type = type_index, .owner_uid = (int32_t)cred->euid};
    // The mount point must exist.
    KernelPath path;
    error = target_of(files, memory, args[1], KERNEL_PATH_FOLLOW, &path, record.prefix, sizeof(record.prefix));
    if (error) return error;
    const KernelMount *parent = path.mount;
    KernelStat status;
    error = path.mount->ops->stat ? path.mount->ops->stat(path.mount->fs, path.node, path.rest, 0, &status)
                                  : -LINUX_ENOENT;
    kernel_path_release(&path);
    if (error) return error < 0 ? error : -LINUX_ENOENT;
    if (type == &kernel_tmpfs_type && kernel_dirent_type(status.mode) != KERNEL_DT_DIR) return -LINUX_ENOTDIR;

    char source[KERNEL_PATH_MAX] = "";
    if (args[0] && (error = guest_copy_string(memory, args[0], source, sizeof(source)))) return error;
    char *data = calloc(1, MOUNT_DATA_MAX + 1);
    if (!data) return -LINUX_ENOMEM;
    if (args[4]) {
        // The options are a string of at most a page; Linux copies the page and stops at its end.
        error = guest_copy_string(memory, args[4], data, MOUNT_DATA_MAX + 1);
        if (error == -LINUX_ENAMETOOLONG) error = -LINUX_EINVAL;
    }
    record.flags = mount_flags(flags);
    if (user) record.flags |= KERNEL_MOUNT_NOSUID | KERNEL_MOUNT_NODEV;
    if (!error) error = type->mount(instance, files->table, source, data, &record);
    free(data);
    if (error) return error;
    int64_t id = kernel_mount_space_add_at(instance, &record, parent);
    if (id < 0) {
        type->unmount(instance, &record, 0);
        return id;
    }
    kernel_files_sync(files, instance);
    return 0;
}

int64_t kernel_sys_umount(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6]) {
    struct Instance *instance = instance_of_caller();
    uint64_t flags = args[1];
    if (flags & ~(uint64_t)(MNT_FORCE | MNT_DETACH | MNT_EXPIRE | UMOUNT_NOFOLLOW)) return -LINUX_EINVAL;
    if ((flags & MNT_EXPIRE) && (flags & (MNT_FORCE | MNT_DETACH))) return -LINUX_EINVAL;
    char prefix[sizeof(((KernelMountRecord *)0)->prefix)];
    KernelPath path;
    int error = target_of(files, memory, args[0], flags & UMOUNT_NOFOLLOW ? 0 : KERNEL_PATH_FOLLOW,
                          &path, prefix, sizeof(prefix));
    if (error) return error == -LINUX_ENAMETOOLONG ? -LINUX_EINVAL : error;
    kernel_path_release(&path);
    KernelMountRecord record;
    if (kernel_mount_space_find(instance, prefix, &record)) {
        // One of the worker's own mounts, or no mount at all.
        for (unsigned i = 0; i < files->fs->mount_count; ++i)
            if (!files->fs->mounts[i].runtime_id && !strcmp(files->fs->mounts[i].prefix, prefix)) return -LINUX_EBUSY;
        return -LINUX_EINVAL;
    }
    const KernelCredentials *cred = kernel_cred_current();
    if (!kernel_cred_capable(cred, KERNEL_CAP_SYS_ADMIN) && (uint32_t)record.owner_uid != cred->euid)
        return -LINUX_EPERM;
    // MNT_EXPIRE marks a mount that is not in use; the instance's mounts are always in use by its
    // daemon, as Linux finds a FUSE mount whose daemon holds it.
    if (flags & MNT_EXPIRE) return -LINUX_EAGAIN;
    const KernelFsType *type = kernel_fs_type_at(record.type);
    if (!(flags & MNT_DETACH) && record.key && type && !type->name) {
        uint32_t id = KERNEL_RUNTIME_MOUNT_ID_BASE + record.id;
        if ((files->fs->cwd.mount && files->fs->cwd.mount->mountinfo_id == id) ||
            (files->fs->root.mount && files->fs->root.mount->mountinfo_id == id) ||
            kernel_files_has_bind_fd(files, id)) return -LINUX_EBUSY;
    }
    if (!(flags & MNT_DETACH) && type && type->busy) {
        if ((files->fs->cwd.mount && files->fs->cwd.mount->runtime_id == record.id) ||
            (files->fs->root.mount && files->fs->root.mount->runtime_id == record.id) || type->busy(instance, &record))
            return -LINUX_EBUSY;
    }
    if (kernel_mount_space_remove(instance, prefix, &record)) return -LINUX_EINVAL;
    type = kernel_fs_type_at(record.type);
    if (type && type->unmount) type->unmount(instance, &record, (flags & MNT_FORCE) != 0);
    kernel_files_sync(files, instance);
    return 0;
}

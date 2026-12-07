// mount(2) and umount2(2) (core/fs/sys_mount.h).

#include "core/fs/sys_mount.h"
#include "core/errno_map.h"
#include "core/instance/instance.h"
#include "core/fs/mount_space.h"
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

static struct Instance *instance_of_caller(void) {
    KernelTask *task = kernel_current;
    struct Instance *instance = task && task->process ? task->process->instance : NULL;
    return instance && instance->mounts ? instance : NULL;
}

// The normalized absolute path of mount(2)'s or umount2(2)'s target, which must fit
// KernelMount.prefix.
static int target_of(KernelFiles *files, const GuestMemory *memory, uint64_t address, char *out, size_t cap) {
    // The mount table currently publishes paths in the instance's root coordinates.
    // Refuse a mutation until it can carry the rooted lookup's dentry into that table.
    if (files->fs->root.mount || files->fs->root_unavailable) return -LINUX_ENOTSUP;
    char name[KERNEL_PATH_MAX];
    char normalized[KERNEL_PATH_MAX];
    int error = guest_copy_string(memory, address, name, sizeof(name));
    if (!error) error = kernel_path_normalize(files->fs->cwd.path, name, normalized, sizeof(normalized), NULL);
    if (error) return error;
    if (strlen(normalized) >= cap) return -LINUX_ENAMETOOLONG;
    strcpy(out, normalized);
    return 0;
}

static int sandbox_mount_access(enum KernelDarwinSandboxPathOp operation, const char *path, const KernelMount *mount) {
    KernelProcess *process = kernel_current->process;
    const char *relative = mount ? kernel_mount_relative_path(mount, path) : NULL;
    return kernel_ptable_darwin_sandbox_path(kernel_cred_table(process), process->pid, operation, path, relative);
}

static int sandbox_mount_target(KernelFiles *files, const char *prefix) {
    int access = sandbox_mount_access(KERNEL_DARWIN_SANDBOX_MOUNT, NULL, NULL);
    if (access <= 0) return access;
    access = sandbox_mount_access(KERNEL_DARWIN_SANDBOX_MOUNT, prefix, kernel_files_find_mount(files, prefix, NULL));
    if (access) return access > 0 ? -LINUX_EPERM : access;
    // The namespace publishes the literal mount prefix. Also check the vnode reached
    // through that path so an alias cannot make a restricted target mountable.
    KernelPath target;
    int error = kernel_path_resolve(files, KERNEL_AT_FDCWD, prefix, KERNEL_PATH_FOLLOW, &target);
    if (error) return error;
    char resolved[KERNEL_PATH_MAX];
    error = kernel_path_guest_name(&target, resolved, sizeof(resolved));
    if (!error) error = sandbox_mount_access(KERNEL_DARWIN_SANDBOX_MOUNT, resolved, target.mount);
    kernel_path_release(&target);
    return error > 0 ? -LINUX_EPERM : error;
}

int64_t kernel_sys_mount(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6]) {
    struct Instance *instance = instance_of_caller();
    if (!instance) return -LINUX_EPERM; // a process without the instance's namespace mounts nothing
    uint64_t flags = args[3];
    if ((flags & (uint64_t)MS_MGC_MASK) == (uint64_t)(uint32_t)MS_MGC_VAL) flags &= ~(uint64_t)(uint32_t)MS_MGC_MASK;
    // Remounting, binding, moving and propagation change mounts that exist: not supported
    // (refactor/12-fuse.md, section 7).
    const uint64_t changes = MS_REMOUNT | MS_BIND | MS_MOVE | MS_UNBINDABLE | MS_PRIVATE | MS_SLAVE | MS_SHARED;
    if (flags & changes) return -LINUX_EINVAL;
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
    if ((error = target_of(files, memory, args[1], record.prefix, sizeof(record.prefix)))) return error;
    // The mount point must exist.
    KernelPath path;
    if ((error = kernel_path_resolve(files, KERNEL_AT_FDCWD, record.prefix, 0, &path))) return error;
    KernelStat status;
    error = path.mount->ops->stat ? path.mount->ops->stat(path.mount->fs, path.node, path.rest, 0, &status)
                                  : -LINUX_ENOENT;
    kernel_path_release(&path);
    if (error) return error < 0 ? error : -LINUX_ENOENT;
    if (status.file_flags & KERNEL_FILE_NOUNLINK) return -LINUX_EPERM;
    if ((error = sandbox_mount_target(files, record.prefix))) return error;

    char source[KERNEL_PATH_MAX] = "";
    if (args[0] && (error = guest_copy_string(memory, args[0], source, sizeof(source)))) return error;
    char *data = calloc(1, MOUNT_DATA_MAX + 1);
    if (!data) return -LINUX_ENOMEM;
    if (args[4]) {
        // The options are a string of at most a page; Linux copies the page and stops at its end.
        error = guest_copy_string(memory, args[4], data, MOUNT_DATA_MAX + 1);
        if (error == -LINUX_ENAMETOOLONG) error = -LINUX_EINVAL;
    }
    if (flags & MS_RDONLY) record.flags |= KERNEL_MOUNT_READ_ONLY;
    if (flags & MS_NOSUID || user) record.flags |= KERNEL_MOUNT_NOSUID;
    if (flags & MS_NODEV || user) record.flags |= KERNEL_MOUNT_NODEV;
    if (flags & MS_NOEXEC) record.flags |= KERNEL_MOUNT_NOEXEC;
    if (!error) error = type->mount(instance, files->table, source, data, &record);
    free(data);
    if (error) return error;
    int64_t id = kernel_mount_space_add(instance, &record);
    if (id < 0) {
        type->unmount(instance, &record, 0);
        return id;
    }
    kernel_files_sync(files, instance);
    return 0;
}

int64_t kernel_sys_umount(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6]) {
    struct Instance *instance = instance_of_caller();
    if (!instance) return -LINUX_EPERM;
    uint64_t flags = args[1];
    if (flags & ~(uint64_t)(MNT_FORCE | MNT_DETACH | MNT_EXPIRE | UMOUNT_NOFOLLOW)) return -LINUX_EINVAL;
    if ((flags & MNT_EXPIRE) && (flags & (MNT_FORCE | MNT_DETACH))) return -LINUX_EINVAL;
    char prefix[sizeof(((KernelMountRecord *)0)->prefix)];
    int error = target_of(files, memory, args[0], prefix, sizeof(prefix));
    if (error) return error == -LINUX_ENAMETOOLONG ? -LINUX_EINVAL : error;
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
    const KernelMount *mount = kernel_files_find_mount(files, record.prefix, NULL);
    int access = sandbox_mount_access(KERNEL_DARWIN_SANDBOX_UNMOUNT, record.prefix, mount);
    if (access) return access > 0 ? -LINUX_EPERM : access;
    // MNT_EXPIRE marks a mount that is not in use; the instance's mounts are always in use by its
    // daemon, as Linux finds a FUSE mount whose daemon holds it.
    if (flags & MNT_EXPIRE) return -LINUX_EAGAIN;
    // Without MNT_DETACH, Linux refuses a mount with open files (EBUSY); here every unmount is
    // lazy: the mount leaves the namespace at once and its open files stay usable until closed
    // (refactor/12-fuse.md, section 7).
    if (kernel_mount_space_remove(instance, &record)) return -LINUX_EINVAL;
    const KernelFsType *type = kernel_fs_type_at(record.type);
    if (type) type->unmount(instance, &record, (flags & MNT_FORCE) != 0);
    kernel_files_sync(files, instance);
    return 0;
}

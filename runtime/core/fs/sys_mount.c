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

static int mount_attached(const KernelFiles *files, uint32_t id) {
    for (unsigned i = 0; i < files->fs->mount_count; ++i)
        if (!files->fs->mounts[i].detached && files->fs->mounts[i].runtime_id == id) return 1;
    return 0;
}

static int sandbox_mount_target(KernelFiles *files, const char *prefix);

static int64_t bind_mount(Instance *instance, KernelFiles *files, const GuestMemory *memory,
                          const uint64_t args[6], uint64_t flags) {
    if (!kernel_cred_capable(kernel_cred_current(), KERNEL_CAP_SYS_ADMIN)) return -LINUX_EPERM;
    KernelMountRecord record = {.owner_uid = (int32_t)kernel_cred_current()->euid};
    KernelPath target;
    int error = target_of(files, memory, args[1], KERNEL_PATH_FOLLOW, &target, record.prefix, sizeof(record.prefix));
    if (error) return error;
    const KernelMount *parent = target.mount;
    if ((error = sandbox_mount_target(files, record.prefix))) {
        kernel_path_release(&target);
        return error;
    }
    if (flags & MS_REMOUNT) {
        error = *target.rest || !parent->bind_origin ? -LINUX_EINVAL
                    : kernel_mount_space_remount(instance, parent->runtime_id, mount_flags(flags), 1, NULL, 0);
        kernel_path_release(&target);
        if (!error) kernel_files_sync(files, instance);
        return error;
    }
    KernelStat status;
    error = parent->ops->stat ? parent->ops->stat(parent->fs, target.node, target.rest, 0, &status) : -LINUX_ENOENT;
    kernel_path_release(&target);
    if (error) return error < 0 ? error : -LINUX_ENOENT;
    if (status.file_flags & KERNEL_FILE_NOUNLINK) return -LINUX_EPERM;
    if (kernel_dirent_type(status.mode) != KERNEL_DT_DIR) return -LINUX_ENOTDIR;

    char path[KERNEL_PATH_MAX];
    KernelPath source;
    error = target_of(files, memory, args[0], KERNEL_PATH_FOLLOW, &source, path, sizeof(path));
    if (error) return error;
    KernelMountPeer peers[KERNEL_MOUNT_MAX];
    kernel_mount_space_peers(instance, files, peers);
    if (peers[source.mount - files->fs->mounts].group == UINT32_MAX) error = -LINUX_EINVAL;
    struct {
        char source[sizeof(record.prefix)];
        char target[sizeof(record.prefix)];
    } children[KERNEL_MOUNT_MAX];
    unsigned child_count = 0;
    for (unsigned i = 0; !error && (flags & MS_REC) && i < files->fs->mount_count; ++i) {
        const KernelMount *mount = &files->fs->mounts[i];
        const char *below = kernel_path_below(mount->prefix, path);
        if (mount->detached || !below || !*below || peers[i].group == UINT32_MAX) continue;
        size_t base = strlen(record.prefix), length = strlen(below);
        if (base + 1 + length >= sizeof(children[0].target)) { error = -LINUX_ENAMETOOLONG; break; }
        if (child_count == KERNEL_MOUNT_MAX) { error = -LINUX_ENOSPC; break; }
        strcpy(children[child_count].source, mount->prefix);
        memcpy(children[child_count].target, record.prefix, base);
        children[child_count].target[base] = '/';
        memcpy(children[child_count].target + base + 1, below, length + 1);
        ++child_count;
    }
    // Attach ancestors before their children, regardless of the process view's
    // longest-prefix-first ordering.
    for (unsigned i = 0; i < child_count; ++i)
        for (unsigned j = i + 1; j < child_count; ++j)
            if (strlen(children[j].source) < strlen(children[i].source)) {
                char swap_source[sizeof(record.prefix)], swap_target[sizeof(record.prefix)];
                strcpy(swap_source, children[i].source);
                strcpy(swap_target, children[i].target);
                strcpy(children[i].source, children[j].source);
                strcpy(children[i].target, children[j].target);
                strcpy(children[j].source, swap_source);
                strcpy(children[j].target, swap_target);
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
    if (id < 0) {
        kernel_mount_bind_cancel(instance, &record);
        return id;
    }
    record.id = (uint32_t)id;
    kernel_files_sync(files, instance);
    if (!mount_attached(files, (uint32_t)id)) {
        kernel_mount_space_remove(instance, &record, 1, 0);
        kernel_files_sync(files, instance);
        return -LINUX_ENOSPC;
    }
    for (unsigned i = 0; i < child_count; ++i) {
        KernelMount *origin = NULL;
        for (unsigned j = 0; j < files->fs->mount_count; ++j)
            if (!files->fs->mounts[j].detached && !strcmp(files->fs->mounts[j].prefix, children[i].source)) {
                origin = &files->fs->mounts[j];
                break;
            }
        if (!origin) { error = -LINUX_ENOENT; break; }
        KernelPath child_source = {.mount = origin, .node = origin->root, .rest = ""};
        KernelMountRecord child = {.owner_uid = (int32_t)kernel_cred_current()->euid};
        strcpy(child.prefix, children[i].target);
        error = kernel_mount_bind_record(&child, &child_source);
        if (error) break;
        KernelPath destination;
        char normalized[sizeof(child.prefix)];
        error = kernel_path_resolve_absolute(files, child.prefix, KERNEL_PATH_FOLLOW,
                                             &destination, normalized, sizeof(normalized));
        if (error) { kernel_mount_bind_cancel(instance, &child); break; }
        int64_t child_id = kernel_mount_space_add_at(instance, &child, destination.mount);
        kernel_path_release(&destination);
        if (child_id < 0) {
            kernel_mount_bind_cancel(instance, &child);
            error = (int)child_id;
            break;
        }
        kernel_files_sync(files, instance);
        if (!mount_attached(files, (uint32_t)child_id)) { error = -LINUX_ENOSPC; break; }
    }
    if (error) {
        kernel_mount_space_remove(instance, &record, 1, 0);
        kernel_files_sync(files, instance);
        return error;
    }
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

// mount -o remount of a mount's root (MS_REMOUNT without MS_BIND), do_remount: the mount's flags
// become those given; a procfs's options too (core/fs/proc_mount.c), the /proc every process starts
// with included. Another file system's options stay as mounted.
static int64_t remount(struct Instance *instance, KernelFiles *files, const GuestMemory *memory, const uint64_t args[6],
                       uint64_t flags) {
    if (!kernel_cred_capable(kernel_cred_current(), KERNEL_CAP_SYS_ADMIN)) return -LINUX_EPERM;
    KernelPath path;
    char prefix[sizeof(((KernelMount *)0)->prefix)];
    int error = target_of(files, memory, args[1], KERNEL_PATH_FOLLOW, &path, prefix, sizeof(prefix));
    if (error) return error;
    const KernelMount *mount = path.mount;
    int root = !*path.rest && !strcmp(prefix, mount->prefix);
    kernel_path_release(&path);
    if (!root) return -LINUX_EINVAL;
    if ((error = sandbox_mount_target(files, prefix))) return error;
    if (mount->ops != &kernel_procfs_ops) {
        if (!mount->runtime_id) return -LINUX_EINVAL;
        error = kernel_mount_space_remount(instance, mount->runtime_id, mount_flags(flags), 0, NULL, 0);
        if (!error) kernel_files_sync(files, instance);
        return error;
    }
    char *data = calloc(1, MOUNT_DATA_MAX + 1);
    if (!data) return -LINUX_ENOMEM;
    if (args[4]) {
        error = guest_copy_string(memory, args[4], data, MOUNT_DATA_MAX + 1);
        if (error == -LINUX_ENAMETOOLONG) error = -LINUX_EINVAL;
    }
    if (!error) error = kernel_procfs_remount(instance, files, mount, data, mount_flags(flags));
    free(data);
    return error;
}

int64_t kernel_sys_mount(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6]) {
    struct Instance *instance = instance_of_caller();
    uint64_t flags = args[3];
    if ((flags & (uint64_t)MS_MGC_MASK) == (uint64_t)(uint32_t)MS_MGC_VAL) flags &= ~(uint64_t)(uint32_t)MS_MGC_MASK;
    if (flags & MS_BIND) return bind_mount(instance, files, memory, args, flags);
    uint64_t propagation = flags & (MS_UNBINDABLE | MS_PRIVATE | MS_SLAVE | MS_SHARED);
    if (propagation) {
        if ((propagation & (propagation - 1)) || (flags & ~(propagation | MS_REC | MS_SILENT))) return -LINUX_EINVAL;
        if (!kernel_cred_capable(kernel_cred_current(), KERNEL_CAP_SYS_ADMIN)) return -LINUX_EPERM;
        KernelPath path;
        char prefix[sizeof(((KernelMount *)0)->prefix)];
        int error = target_of(files, memory, args[1], KERNEL_PATH_FOLLOW, &path, prefix, sizeof(prefix));
        if (error) return error;
        if ((error = sandbox_mount_target(files, prefix))) {
            kernel_path_release(&path);
            return error;
        }
        KernelMountPropagation kind = propagation == MS_SHARED ? KERNEL_PROP_SHARED
                                   : propagation == MS_SLAVE ? KERNEL_PROP_SLAVE
                                   : propagation == MS_UNBINDABLE ? KERNEL_PROP_UNBINDABLE : KERNEL_PROP_PRIVATE;
        error = *path.rest ? -LINUX_EINVAL
                          : kernel_mount_space_propagation(instance, files, path.mount, (flags & MS_REC) != 0, kind);
        kernel_path_release(&path);
        return error;
    }
    if (flags & MS_MOVE) return -LINUX_EINVAL;
    if (flags & MS_REMOUNT) return remount(instance, files, memory, args, flags);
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
    const KernelMount *mount = kernel_files_find_mount(files, record.prefix, NULL);
    int access = sandbox_mount_access(KERNEL_DARWIN_SANDBOX_UNMOUNT, record.prefix, mount);
    if (access) return access > 0 ? -LINUX_EPERM : access;
    // MNT_EXPIRE marks a mount that is not in use; the instance's mounts are always in use by its
    // daemon, as Linux finds a FUSE mount whose daemon holds it.
    if (flags & MNT_EXPIRE) return -LINUX_EAGAIN;
    const KernelFsType *type = kernel_fs_type_at(record.type);
    if (!(flags & MNT_DETACH) && record.key && type && !type->name) {
        uint32_t id = KERNEL_RUNTIME_MOUNT_ID_BASE + record.id;
        if ((files->fs->cwd.mount && files->fs->cwd.mount->mountinfo_id == id) ||
            (files->fs->root.mount && files->fs->root.mount->mountinfo_id == id) ||
            kernel_files_has_mount_fd(files, id)) return -LINUX_EBUSY;
    }
    if (!(flags & MNT_DETACH) && type && type->busy) {
        if ((files->fs->cwd.mount && files->fs->cwd.mount->runtime_id == record.id) ||
            (files->fs->root.mount && files->fs->root.mount->runtime_id == record.id) || type->busy(instance, &record))
            return -LINUX_EBUSY;
    }
    error = kernel_mount_space_remove(instance, &record, (flags & MNT_DETACH) != 0, (flags & MNT_FORCE) != 0);
    if (error) return error;
    kernel_files_sync(files, instance);
    return 0;
}

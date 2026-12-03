// The kernel's own file systems of one process, and the path-based entry points over them
// (core/vfs.h).

#include "vfs.h"
#include "errno_map.h"

#include <stdio.h>
#include <string.h>

void kernel_vfs_init(KernelVfs *vfs, GuestMachine machine, unsigned mount_flags,
                     const GuestMemory *memory, GuestFdTable *files,
                     int (*get_random)(void *buf, size_t len),
                     int64_t (*get_pid)(void), int64_t (*get_ppid)(void)) {
    memset(vfs, 0, sizeof(*vfs));
    kernel_procfs_init(&vfs->proc, machine, memory, files, get_pid, get_ppid);
    vfs->dev = (KernelDevFs){.files = files, .get_random = get_random};
    if ((mount_flags & KERNEL_VFS_MOUNT_TMP) && (kernel_tmpfs_init(&vfs->tmp) || kernel_tmpfs_init(&vfs->shm)))
        mount_flags &= ~(unsigned)KERNEL_VFS_MOUNT_TMP;
    vfs->mount_flags = mount_flags;
    vfs->etc = (KernelMount){.prefix = "/etc", .ops = &kernel_etc_defaults_ops, .flags = KERNEL_MOUNT_READ_ONLY};
    kernel_files_init(&vfs->mounts, files, machine, NULL);
    kernel_vfs_mount(vfs, &vfs->mounts);
}

void kernel_vfs_set_executable(KernelVfs *vfs, GuestFileDescription *file) {
    kernel_procfs_set_executable(&vfs->proc, file);
}

void kernel_vfs_set_process_info(KernelVfs *vfs, const char *exe_path, size_t argc, char *const argv[]) {
    kernel_procfs_set_process(&vfs->proc, exe_path, argc, argv);
}

int kernel_vfs_mount(KernelVfs *vfs, KernelFiles *files) {
    const struct {
        unsigned flag;
        const char *prefix;
        const KernelFsOps *ops;
        void *fs;
    } mounts[] = {
        {KERNEL_VFS_MOUNT_PROC, "/proc", &kernel_procfs_ops, &vfs->proc},
        {KERNEL_VFS_MOUNT_DEV, "/dev", &kernel_devfs_ops, &vfs->dev},
        {KERNEL_VFS_MOUNT_SYS, "/sys", &kernel_sysfs_ops, NULL},
        {KERNEL_VFS_MOUNT_TMP, "/tmp", &kernel_tmpfs_ops, &vfs->tmp},
        {KERNEL_VFS_MOUNT_TMP, "/dev/shm", &kernel_tmpfs_ops, &vfs->shm},
    };
    for (size_t i = 0; i < sizeof(mounts) / sizeof(mounts[0]); ++i)
        if ((vfs->mount_flags & mounts[i].flag) &&
            !kernel_files_mount(files, mounts[i].prefix, mounts[i].ops, mounts[i].fs, (KernelFsNode){0}, 0))
            return -LINUX_ENOMEM;
    if (vfs->mount_flags & KERNEL_VFS_MOUNT_IDENTITY) {
        for (size_t i = 0; kernel_etc_identity_files[i]; ++i) {
            char prefix[64];
            snprintf(prefix, sizeof(prefix), "/etc/%s", kernel_etc_identity_files[i]);
            vfs->identity[i] = (KernelFileMount){.open = kernel_etc_identity_open,
                                                 .snapshot = kernel_etc_identity_snapshot,
                                                 .source = (void *)kernel_etc_identity_files[i]};
            if (!kernel_files_mount(files, prefix, &kernel_filemount_ops, &vfs->identity[i], (KernelFsNode){0},
                                    KERNEL_MOUNT_READ_ONLY))
                return -LINUX_ENOMEM;
        }
    }
    if (vfs->mount_flags & KERNEL_VFS_MOUNT_TMP) {
        kernel_tmpfs_set_mount_point(&vfs->tmp, "/tmp");
        kernel_tmpfs_set_mount_point(&vfs->shm, "/dev/shm");
        vfs->tmp.block = vfs->shm.block = files->block;
    }
    // /proc/self/fd describes files by the table they were opened from: the last one mounted.
    vfs->proc.mounts = files;
    return 0;
}

// ---- Path-based entry points ------------------------------------------------------------------

// The mount that holds `path`, or NULL when the host resolves it: outside every mount, or one of
// the host's devices below /dev (terminals).
static const KernelMount *mount_of(KernelVfs *vfs, const char *path, const char **rest) {
    const KernelMount *mount = kernel_files_find_mount(&vfs->mounts, path, rest);
    if (mount && mount->ops == &kernel_devfs_ops && !kernel_devfs_defines(*rest)) return NULL;
    return mount;
}

static int64_t open_in(KernelVfs *vfs, const KernelMount *mount, const char *rest, uint64_t kflags, uint32_t mode) {
    if (!mount->ops->open) return -LINUX_EPERM;
    KernelOpened opened;
    int error = mount->ops->open(mount->fs, mount->root, rest, kflags, mode, &opened);
    return error ? error : kernel_files_install(vfs->mounts.table, &opened, kflags);
}

int64_t kernel_vfs_try_open(KernelVfs *vfs, const char *abs_path, int dir_required, uint64_t kflags, uint32_t mode) {
    const char *rest;
    const KernelMount *mount = mount_of(vfs, abs_path, &rest);
    if (!mount) return KERNEL_VFS_PASSTHROUGH;
    return open_in(vfs, mount, rest, kflags | (dir_required ? KOPEN_DIRECTORY : 0), mode);
}

// stat of a magic link that is followed: the stat of the open file it names, when that is a
// kernel object; the link itself otherwise, as these hosts have no way to stat a host file here.
static int stat_opened(const KernelMount *mount, const char *rest, KernelStat *out) {
    KernelOpened opened;
    int error = mount->ops->open(mount->fs, mount->root, rest, KOPEN_PATH, 0, &opened);
    if (error) return error;
    const GuestFdResource *resource = kernel_opened_resource(&opened);
    error = resource->ops && resource->ops->stat ? resource->ops->stat(resource->metadata, out)
                                                 : mount->ops->stat(mount->fs, mount->root, rest, 1, out);
    kernel_opened_release(&opened);
    return error;
}

int64_t kernel_vfs_try_stat(KernelVfs *vfs, const char *abs_path, int nofollow, KernelStat *out) {
    const char *rest;
    const KernelMount *mount = mount_of(vfs, abs_path, &rest);
    if (!mount) return KERNEL_VFS_PASSTHROUGH;
    if (!mount->ops->stat) return -LINUX_EPERM;
    int error = mount->ops->stat(mount->fs, mount->root, rest, nofollow, out);
    return error == KERNEL_FS_STAT_OPENED ? stat_opened(mount, rest, out) : error;
}

int64_t kernel_vfs_try_readlink(KernelVfs *vfs, const char *abs_path, char *out, size_t cap) {
    const char *rest;
    const KernelMount *mount = mount_of(vfs, abs_path, &rest);
    if (!mount) return KERNEL_VFS_PASSTHROUGH;
    return mount->ops->readlink ? mount->ops->readlink(mount->fs, mount->root, rest, out, cap) : -LINUX_EINVAL;
}

int64_t kernel_vfs_try_mkdir(KernelVfs *vfs, const char *abs_path, uint32_t mode) {
    const char *rest;
    const KernelMount *mount = mount_of(vfs, abs_path, &rest);
    if (!mount) return KERNEL_VFS_PASSTHROUGH;
    return mount->ops->mkdir ? mount->ops->mkdir(mount->fs, mount->root, rest, mode) : -LINUX_EPERM;
}

int64_t kernel_vfs_try_unlink(KernelVfs *vfs, const char *abs_path, int rmdir_only) {
    const char *rest;
    const KernelMount *mount = mount_of(vfs, abs_path, &rest);
    if (!mount) return KERNEL_VFS_PASSTHROUGH;
    return mount->ops->unlink ? mount->ops->unlink(mount->fs, mount->root, rest, rmdir_only) : -LINUX_EPERM;
}

int64_t kernel_vfs_try_rename(KernelVfs *vfs, const char *old_abs, const char *new_abs) {
    const char *from, *to;
    const KernelMount *source = mount_of(vfs, old_abs, &from), *target = mount_of(vfs, new_abs, &to);
    if (!source && !target) return KERNEL_VFS_PASSTHROUGH;
    if (source != target) return -LINUX_EXDEV;
    if (!source->ops->rename) return -LINUX_EPERM;
    return source->ops->rename(source->fs, source->root, from, source->root, to, 0);
}

int64_t kernel_vfs_try_symlink(KernelVfs *vfs, const char *target, const char *link_abs) {
    const char *rest;
    const KernelMount *mount = mount_of(vfs, link_abs, &rest);
    if (!mount) return KERNEL_VFS_PASSTHROUGH;
    return mount->ops->symlink ? mount->ops->symlink(mount->fs, target, mount->root, rest) : -LINUX_EPERM;
}

int64_t kernel_vfs_try_access(KernelVfs *vfs, const char *abs_path, uint32_t mode) {
    (void)mode;
    KernelStat status;
    return kernel_vfs_try_stat(vfs, abs_path, 0, &status);
}

int64_t kernel_vfs_try_statfs(KernelVfs *vfs, const char *abs_path, KernelStatfs *out) {
    const char *rest;
    const KernelMount *mount = mount_of(vfs, abs_path, &rest);
    if (!mount) return KERNEL_VFS_PASSTHROUGH;
    return mount->ops->statfs ? mount->ops->statfs(mount->fs, mount->root, rest, out) : -LINUX_ENOSYS;
}

// The default /etc files answer only for what they define; the host's ENOENT stands otherwise.
static const char *etc_default(KernelVfs *vfs, const char *path) {
    return (vfs->mount_flags & KERNEL_VFS_ETC_FALLBACK) ? kernel_path_below(path, vfs->etc.prefix) : NULL;
}

int64_t kernel_vfs_try_etc_fallback_open(KernelVfs *vfs, const char *abs_path, uint64_t kflags) {
    const char *rest = etc_default(vfs, abs_path);
    if (!rest) return KERNEL_VFS_PASSTHROUGH;
    int64_t result = open_in(vfs, &vfs->etc, rest, kflags, 0);
    return result == -LINUX_ENOENT ? KERNEL_VFS_PASSTHROUGH : result;
}

int64_t kernel_vfs_try_etc_fallback_stat(KernelVfs *vfs, const char *abs_path, KernelStat *out) {
    const char *rest = etc_default(vfs, abs_path);
    if (!rest) return KERNEL_VFS_PASSTHROUGH;
    int error = vfs->etc.ops->stat(vfs->etc.fs, vfs->etc.root, rest, 0, out);
    return error == -LINUX_ENOENT ? KERNEL_VFS_PASSTHROUGH : error;
}

int kernel_vfs_dir_path(KernelVfs *vfs, int fd, char *out, size_t cap) {
    return kernel_files_directory_path(&vfs->mounts, fd, out, cap);
}

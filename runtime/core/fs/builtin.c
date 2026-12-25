// The kernel's own file systems of one process (core/fs/builtin.h).

#include "builtin.h"
#include "core/instance/instance.h"
#include "core/fs/binfmt_misc.h"
#include "../linux_errno.h"

#include <stdio.h>
#include <string.h>

void kernel_builtin_set_machine(KernelBuiltinMounts *vfs, GuestMachine machine) { vfs->proc.machine = machine; }

void kernel_builtin_init(KernelBuiltinMounts *vfs, GuestMachine machine, unsigned mount_flags,
                         struct Instance *instance, const GuestMemory *memory, GuestFdTable *files,
                         int64_t (*get_pid)(void), int64_t (*get_ppid)(void)) {
    memset(vfs, 0, sizeof(*vfs));
    kernel_procfs_init(&vfs->proc, machine, memory, files, get_pid, get_ppid);
    vfs->dev = (KernelDevFs){.files = files, .pseudo_terminals = (mount_flags & KERNEL_BUILTIN_PTS) != 0};
    if ((mount_flags & KERNEL_BUILTIN_TMP) && kernel_tmpfs_attach(&vfs->tmp, instance, "/tmp"))
        mount_flags &= ~(unsigned)KERNEL_BUILTIN_TMP;
    if ((mount_flags & KERNEL_BUILTIN_UDEV) && kernel_tmpfs_attach(&vfs->udev, instance, "/run/udev"))
        mount_flags &= ~(unsigned)KERNEL_BUILTIN_UDEV;
    // Every worker has /dev/shm, where POSIX shared memory (shm_open) lives.
    const KernelStat dev_root = {.mode = 0040755};
    if ((mount_flags & KERNEL_BUILTIN_DEV) && !kernel_tmpfs_attach_as(&vfs->dev_storage, instance, "/dev", &dev_root))
        vfs->dev.storage = &vfs->dev_storage;
    vfs->shm_mounted = (mount_flags & KERNEL_BUILTIN_DEV) && !kernel_tmpfs_attach(&vfs->shm, instance, "/dev/shm");
    vfs->mount_flags = mount_flags;
    vfs->binfmt = instance ? instance->binfmt : NULL;
    vfs->etc = (KernelMount){.prefix = "/etc", .ops = &kernel_etc_defaults_ops, .flags = KERNEL_MOUNT_READ_ONLY};
}

void kernel_builtin_set_executable(KernelBuiltinMounts *vfs, GuestFileDescription *file) {
    kernel_procfs_set_executable(&vfs->proc, file);
}

void kernel_builtin_set_process_info(KernelBuiltinMounts *vfs, const char *exe_path, size_t argc, char *const argv[]) {
    kernel_procfs_set_process(&vfs->proc, exe_path, argc, argv);
}

static int missing_or_empty_hosts(KernelFiles *files, const char *name) {
    KernelPath path;
    int error = kernel_path_resolve(files, KERNEL_AT_FDCWD, name, 0, &path);
    if (error) return error == -LINUX_ENOENT;
    KernelStat status;
    const KernelMount *mount = path.mount;
    error = mount->ops->stat ? mount->ops->stat(mount->fs, path.node, path.rest, 1, &status) : -LINUX_ENOSYS;
    kernel_path_release(&path);
    return error == -LINUX_ENOENT ||
           (!error && kernel_dirent_type(status.mode) == KERNEL_DT_REG && status.size == 0);
}

int kernel_builtin_mount(KernelBuiltinMounts *vfs, KernelFiles *files) {
    const struct {
        unsigned flag;
        const char *prefix;
        const KernelFsOps *ops;
        void *fs;
    } mounts[] = {
        {KERNEL_BUILTIN_PROC, "/proc", &kernel_procfs_ops, &vfs->proc},
        {KERNEL_BUILTIN_PROC, "/proc/sys/fs/binfmt_misc", &kernel_binfmt_fs_ops, vfs->binfmt},
        {KERNEL_BUILTIN_DEV, "/dev", &kernel_devfs_ops, &vfs->dev},
        {KERNEL_BUILTIN_SYS, "/sys", &kernel_sysfs_ops, NULL},
        {KERNEL_BUILTIN_TRACE, "/sys/kernel/tracing", &kernel_tracefs_ops, NULL},
        {KERNEL_BUILTIN_TMP, "/tmp", &kernel_tmpfs_ops, &vfs->tmp},
        {KERNEL_BUILTIN_DEV, "/dev/shm", &kernel_tmpfs_ops, &vfs->shm},
        {KERNEL_BUILTIN_UDEV, "/run/udev", &kernel_tmpfs_ops, &vfs->udev},
    };
    for (size_t i = 0; i < sizeof(mounts) / sizeof(mounts[0]); ++i)
        if ((vfs->mount_flags & mounts[i].flag) && (mounts[i].fs != &vfs->shm || vfs->shm_mounted) &&
            (mounts[i].ops != &kernel_binfmt_fs_ops || mounts[i].fs != NULL) &&
            !kernel_files_mount(files, mounts[i].prefix, mounts[i].ops, mounts[i].fs, (KernelFsNode){0}, 0))
            return -LINUX_ENOMEM;
    if (vfs->mount_flags & (KERNEL_BUILTIN_IDENTITY | KERNEL_BUILTIN_DEFAULT_HOSTS)) {
        for (size_t i = 0; kernel_etc_identity_files[i]; ++i) {
            const char *name = kernel_etc_identity_files[i];
            char prefix[64];
            snprintf(prefix, sizeof(prefix), "/etc/%s", name);
            if (!(vfs->mount_flags & KERNEL_BUILTIN_IDENTITY) &&
                (strcmp(name, "hosts") || !missing_or_empty_hosts(files, prefix)))
                continue;
            vfs->identity[i] = (KernelFileMount){.open = kernel_etc_identity_open,
                                                 .snapshot = kernel_etc_identity_snapshot,
                                                 .source = (void *)name};
            if (!kernel_files_mount(files, prefix, &kernel_filemount_ops, &vfs->identity[i], (KernelFsNode){0},
                                    KERNEL_MOUNT_READ_ONLY))
                return -LINUX_ENOMEM;
        }
    }
    vfs->dev_storage.block = vfs->tmp.block = vfs->shm.block = vfs->udev.block = files->block;
    if (vfs->mount_flags & KERNEL_BUILTIN_SHM_OBJECTS) files->shm_objects = &vfs->shm_objects;
    // /proc/self/fd describes files by the table they were opened from: the last one mounted.
    vfs->proc.mounts = files;
    return 0;
}

int kernel_builtin_join(KernelBuiltinMounts *vfs, struct Instance *instance, KernelFiles *files) {
    int error = 0;
    // Windows builds the worker's mount table before it maps the instance. Mount the
    // instance-wide registry once it becomes available, before a restored snapshot
    // checks that all of its file systems are present.
    if ((vfs->mount_flags & KERNEL_BUILTIN_PROC) && !vfs->binfmt && instance->binfmt) {
        if (!kernel_files_mount(files, "/proc/sys/fs/binfmt_misc", &kernel_binfmt_fs_ops,
                                instance->binfmt, (KernelFsNode){0}, 0))
            return -LINUX_ENOMEM;
        vfs->binfmt = instance->binfmt;
    }
    if (vfs->mount_flags & KERNEL_BUILTIN_TMP) error = kernel_tmpfs_attach(&vfs->tmp, instance, "/tmp");
    const KernelStat dev_root = {.mode = 0040755};
    if (!error && vfs->dev.storage) error = kernel_tmpfs_attach_as(&vfs->dev_storage, instance, "/dev", &dev_root);
    if (!error && vfs->shm_mounted) error = kernel_tmpfs_attach(&vfs->shm, instance, "/dev/shm");
    if (!error && (vfs->mount_flags & KERNEL_BUILTIN_UDEV))
        error = kernel_tmpfs_attach(&vfs->udev, instance, "/run/udev");
    return error;
}

void kernel_builtin_exit(KernelBuiltinMounts *vfs) {
    kernel_tmpfs_process_exit(&vfs->dev_storage);
    kernel_tmpfs_process_exit(&vfs->tmp);
    kernel_tmpfs_process_exit(&vfs->shm);
    kernel_tmpfs_process_exit(&vfs->shm_objects);
    kernel_tmpfs_process_exit(&vfs->udev);
}

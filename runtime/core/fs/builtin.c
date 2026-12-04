// The kernel's own file systems of one process (core/fs/builtin.h).

#include "builtin.h"
#include "../errno_map.h"

#include <stdio.h>
#include <string.h>

void kernel_builtin_init(KernelBuiltinMounts *vfs, GuestMachine machine, unsigned mount_flags,
                         const GuestMemory *memory, GuestFdTable *files,
                         int (*get_random)(void *buf, size_t len),
                         int64_t (*get_pid)(void), int64_t (*get_ppid)(void)) {
    memset(vfs, 0, sizeof(*vfs));
    kernel_procfs_init(&vfs->proc, machine, memory, files, get_pid, get_ppid);
    vfs->dev = (KernelDevFs){.files = files, .get_random = get_random};
    if ((mount_flags & KERNEL_BUILTIN_TMP) && kernel_tmpfs_attach(&vfs->tmp, NULL, "/tmp"))
        mount_flags &= ~(unsigned)KERNEL_BUILTIN_TMP;
    // Every worker has /dev/shm, where POSIX shared memory (shm_open) lives.
    vfs->shm_mounted = (mount_flags & KERNEL_BUILTIN_DEV) && !kernel_tmpfs_attach(&vfs->shm, NULL, "/dev/shm");
    vfs->mount_flags = mount_flags;
    vfs->etc = (KernelMount){.prefix = "/etc", .ops = &kernel_etc_defaults_ops, .flags = KERNEL_MOUNT_READ_ONLY};
}

void kernel_builtin_set_executable(KernelBuiltinMounts *vfs, GuestFileDescription *file) {
    kernel_procfs_set_executable(&vfs->proc, file);
}

void kernel_builtin_set_process_info(KernelBuiltinMounts *vfs, const char *exe_path, size_t argc, char *const argv[]) {
    kernel_procfs_set_process(&vfs->proc, exe_path, argc, argv);
}

int kernel_builtin_mount(KernelBuiltinMounts *vfs, KernelFiles *files) {
    const struct {
        unsigned flag;
        const char *prefix;
        const KernelFsOps *ops;
        void *fs;
    } mounts[] = {
        {KERNEL_BUILTIN_PROC, "/proc", &kernel_procfs_ops, &vfs->proc},
        {KERNEL_BUILTIN_DEV, "/dev", &kernel_devfs_ops, &vfs->dev},
        {KERNEL_BUILTIN_SYS, "/sys", &kernel_sysfs_ops, NULL},
        {KERNEL_BUILTIN_TMP, "/tmp", &kernel_tmpfs_ops, &vfs->tmp},
        {KERNEL_BUILTIN_DEV, "/dev/shm", &kernel_tmpfs_ops, &vfs->shm},
    };
    for (size_t i = 0; i < sizeof(mounts) / sizeof(mounts[0]); ++i)
        if ((vfs->mount_flags & mounts[i].flag) && (mounts[i].fs != &vfs->shm || vfs->shm_mounted) &&
            !kernel_files_mount(files, mounts[i].prefix, mounts[i].ops, mounts[i].fs, (KernelFsNode){0}, 0))
            return -LINUX_ENOMEM;
    if (vfs->mount_flags & KERNEL_BUILTIN_IDENTITY) {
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
    vfs->tmp.block = vfs->shm.block = files->block;
    // /proc/self/fd describes files by the table they were opened from: the last one mounted.
    vfs->proc.mounts = files;
    return 0;
}

int kernel_builtin_join(KernelBuiltinMounts *vfs, struct Instance *instance) {
    int error = 0;
    if (vfs->mount_flags & KERNEL_BUILTIN_TMP) error = kernel_tmpfs_attach(&vfs->tmp, instance, "/tmp");
    if (!error && vfs->shm_mounted) error = kernel_tmpfs_attach(&vfs->shm, instance, "/dev/shm");
    return error;
}

void kernel_builtin_exit(KernelBuiltinMounts *vfs) {
    kernel_tmpfs_process_exit(&vfs->tmp);
    kernel_tmpfs_process_exit(&vfs->shm);
}

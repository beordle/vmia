// The kernel's own file systems of one process (core/vfs.h).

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
    if (vfs->mount_flags & KERNEL_VFS_MOUNT_TMP) vfs->tmp.block = vfs->shm.block = files->block;
    // /proc/self/fd describes files by the table they were opened from: the last one mounted.
    vfs->proc.mounts = files;
    return 0;
}

#include "core/task/shared_file.h"

#include "core/linux_errno.h"
#include "core/fs/imagefs.h"
#include "core/instance/instance.h"
#include "core/ipc/mqueue.h"
#include "core/net/netlink.h"
#include "core/task/signalfd.h"
#include "core/tty/pty.h"

int kernel_shared_file_of(const KernelFiles *files, const GuestFdResource *resource, int create,
                          KernelSharedFile *out) {
    const KernelFileOps *ops = resource->kind == GUEST_FILE_KERNEL ? resource->ops : NULL;
    if (!ops || !ops->share) return 0;
    KernelSharedFile file = {.maker = ops->remade_by};
    if (file.maker == KERNEL_REMADE_BY_MOUNT && !(file.mount = kernel_files_mount_key(files, resource))) return 0;
    int shared = ops->share(resource->metadata, create, &file.id, &file.identity);
    if (shared > 0) *out = file;
    return shared;
}

int kernel_shared_file_adopt(const KernelFiles *files, KernelProcess *process, const KernelSharedFile *file,
                             GuestFdResource *out) {
    if (!process) return -LINUX_ESTALE;
    switch (file->maker) {
    case KERNEL_REMADE_BY_IMAGE: return kernel_imagefs_adopt(process->instance, file->id, out);
    case KERNEL_REMADE_BY_MOUNT:
        return kernel_files_adopt_description(files, file->mount, process->instance, file->id, file->identity, out);
    case KERNEL_REMADE_BY_SIGNALFD: return kernel_signalfd_adopt(process, file->id, out);
    case KERNEL_REMADE_BY_NETLINK: return kernel_netlink_adopt(process->instance, file->id, out);
    case KERNEL_REMADE_BY_PTY: return kernel_pty_adopt(process->instance, file->id, out);
    case KERNEL_REMADE_BY_MQUEUE: return kernel_mqueue_adopt(process->instance, file->id, out);
    default: return -LINUX_ESTALE;
    }
}

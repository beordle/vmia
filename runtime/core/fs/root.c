#include "root.h"
#include "builtin.h"
#include "core/linux_errno.h"

KernelMount *kernel_root_mount(KernelRoot *root, const KernelRootSource *source, KernelFiles *files, int *error) {
    *root = (KernelRoot){.kind = source->kind};
    *error = 0;
    KernelFsLayer lower;
    switch (source->kind) {
    case KERNEL_ROOT_EMPTY:
        if ((*error = kernel_tmpfs_attach(&root->memory, NULL, "/"))) return NULL;
        root->memory_used = true;
        return kernel_files_mount(files, "/", &kernel_tmpfs_ops, &root->memory, (KernelFsNode){0}, 0);
    case KERNEL_ROOT_DIRECTORY:
        if (!source->upper)
            return kernel_files_mount(files, "/", source->directory.ops, source->directory.fs, source->directory.root,
                                      source->directory_read_only ? KERNEL_MOUNT_READ_ONLY : 0);
        lower = source->directory;
        break;
    case KERNEL_ROOT_PACK:
        if ((*error = kernel_imagefs_init(&root->image, source->pack, source->pack_size))) return NULL;
        root->image.host_file = source->pack_file;
        lower = (KernelFsLayer){kernel_indexfs_ops_of(&root->image.index), &root->image.index,
                                kernel_imagefs_root(&root->image)};
        if (source->pack_alone && !source->upper)
            return kernel_files_mount(files, "/", lower.ops, lower.fs, lower.root, KERNEL_MOUNT_READ_ONLY);
        break;
    default:
        *error = -LINUX_EINVAL;
        return NULL;
    }
    KernelFsLayer upper;
    if (source->upper) {
        upper = *source->upper;
    } else {
        if ((*error = kernel_tmpfs_attach(&root->memory, NULL, "/"))) return NULL;
        root->memory_used = true;
        upper = (KernelFsLayer){&kernel_tmpfs_ops, &root->memory, {0, 0}};
    }
    if ((*error = kernel_overlayfs_init(&root->overlay, upper, &lower, 1))) return NULL;
    root->overlay_used = true;
    KernelMount *mount =
        kernel_files_mount(files, "/", &kernel_overlayfs_ops, &root->overlay, kernel_overlayfs_root(&root->overlay), 0);
    if (!mount) *error = -LINUX_ENOMEM;
    return mount;
}

int kernel_root_join(KernelRoot *root, struct Instance *instance) {
    return root->memory_used ? kernel_tmpfs_attach(&root->memory, instance, "/") : 0;
}

unsigned kernel_root_builtins(KernelRootKind kind) { return kind == KERNEL_ROOT_DIRECTORY ? 0 : KERNEL_BUILTIN_TMP; }

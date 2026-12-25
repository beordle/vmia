// The guest's mount table (core/fs/mount_plan.h).

#include "mount_plan.h"
#include "core/fs/imagefs.h"
#include "core/instance/instance.h"
#include "../linux_errno.h"

#include <string.h>

// The entry of `prefix` in the table: kernel_files_mount keeps it sorted, so an entry moves as
// others are added.
static KernelMount *find(KernelFiles *files, const char *prefix) {
    for (unsigned i = 0; i < files->fs->mount_count; ++i)
        if (!strcmp(files->fs->mounts[i].prefix, prefix)) return &files->fs->mounts[i];
    return NULL;
}

static int has_dir(const KernelMountPlan *plan, const char *path) {
    for (size_t i = 0; i < plan->dir_count; ++i)
        if (!strcmp(plan->dirs[i].path, path)) return 1;
    return 0;
}

// Whether the root, as mounted, has the directory `path`.
static int root_has(KernelFiles *files, const char *path) {
    KernelPath found;
    if (kernel_path_resolve(files, KERNEL_AT_FDCWD, path, 0, &found)) return 0;
    kernel_path_release(&found);
    return 1;
}

// The root; a tmpfs of it is the process's own until the table joins the instance.
static const char *mount_root(KernelMountTable *table, const KernelMountPlan *plan, KernelFiles *files) {
    const KernelFsLayer *lower = plan->root.ops ? &plan->root : NULL;
    if (lower && plan->upper == KERNEL_MOUNT_UPPER_NONE)
        return kernel_files_mount(files, "/", lower->ops, lower->fs, lower->root, plan->root_flags)
                   ? NULL
                   : "cannot mount the root directory";
    KernelFsLayer upper = plan->upper_dir;
    if (!lower || plan->upper == KERNEL_MOUNT_UPPER_TMPFS) {
        table->has_root_status = lower && lower->ops->stat &&
                                 !lower->ops->stat(lower->fs, lower->root, "", 1, &table->root_status);
        if (kernel_tmpfs_attach_as(&table->upper, NULL, "/", table->has_root_status ? &table->root_status : NULL))
            return "no memory for the root's upper layer";
        table->upper.block = files->block;
        upper = (KernelFsLayer){&kernel_tmpfs_ops, &table->upper, {0, 0}};
    }
    if (!lower)
        return kernel_files_mount(files, "/", upper.ops, upper.fs, upper.root, 0) ? NULL : "cannot mount the root";
    if (kernel_overlayfs_init(&table->overlay, upper, lower, 1)) return "no memory for the root overlay";
    table->overlaid = 1;
    return kernel_files_mount(files, "/", &kernel_overlayfs_ops, &table->overlay, kernel_overlayfs_root(&table->overlay),
                              0)
               ? NULL
               : "cannot mount the root overlay";
}

const char *kernel_mount_table_build(KernelMountTable *table, const KernelMountPlan *plan, KernelFiles *files,
                                     const KernelMountProcess *process, struct Instance *instance) {
    memset(table, 0, sizeof(*table));
    table->root_image = kernel_imagefs_of(plan->root.ops, plan->root.fs);
    if (table->root_image && !plan->defer_page_index) kernel_imagefs_index_pages(table->root_image);
    const char *failed = mount_root(table, plan, files);
    if (failed) return failed;
    for (size_t i = 0; i < plan->dir_count; ++i) {
        const KernelMountPlanDir *dir = &plan->dirs[i];
        if (!strcmp(dir->path, "/")) return "a host directory at / is the root, not one more";
        if (!kernel_files_mount(files, dir->path, dir->layer.ops, dir->layer.fs, dir->layer.root, dir->flags))
            return "cannot mount a host directory at its guest path";
    }
    unsigned builtins = KERNEL_BUILTIN_PROC | KERNEL_BUILTIN_DEV | KERNEL_BUILTIN_PTS | KERNEL_BUILTIN_SYS |
                        KERNEL_BUILTIN_TRACE | KERNEL_BUILTIN_IDENTITY | KERNEL_BUILTIN_SHM_OBJECTS;
    // A host directory holds its own /tmp, read-only or not, as a bind mount of it would: how a mount
    // caches (immutable or not) never changes what the guest sees below it.
    if (!has_dir(plan, "/tmp") && !(plan->root.ops && plan->root_is_host)) builtins |= KERNEL_BUILTIN_TMP;
    if (!has_dir(plan, "/run/udev") && root_has(files, "/run/udev")) builtins |= KERNEL_BUILTIN_UDEV;
    kernel_builtin_init(&table->vfs, process->machine, builtins, instance, process->memory, process->files,
                        process->get_pid, process->get_ppid);
    if (kernel_builtin_mount(&table->vfs, files)) return "cannot mount the kernel's file systems";
    if (plan->gpu_driver && plan->gpu_driver->egl_bytes && plan->gpu_driver->glesv2_bytes &&
        kernel_gpu_driver_mount(&table->gpu_driver, plan->gpu_driver, instance, files))
        return "cannot mount the guest GPU driver";
    if (instance && kernel_mount_table_join(table, instance, files)) return "cannot join the instance's file systems";
    // The table is complete: its entries stay where they are.
    KernelMount *root = find(files, "/"), *dev = find(files, "/dev");
    if (root) {
        root->fallback = &table->vfs.etc;
        if (table->overlaid) {
            root->stat_tree = plan->overlay_stat_tree;
            root->volume_tree = plan->overlay_volume_tree;
            root->stat_crossing = plan->overlay_stat_crossing;
            root->open_tree = plan->overlay_open_tree;
        }
    }
    if (dev && plan->devices) {
        if (!plan->devices->fs) plan->devices->fs = root;
        dev->fallback = plan->devices;
    }
    return NULL;
}

int kernel_mount_table_join(KernelMountTable *table, struct Instance *instance, KernelFiles *files) {
    if (table->root_image) {
        table->root_image->instance = instance;
        instance->root_image = table->root_image;
    }
    int error = kernel_builtin_join(&table->vfs, instance, files);
    if (!error) error = kernel_gpu_driver_join(&table->gpu_driver, instance);
    if (!error && table->upper.store)
        error = kernel_tmpfs_attach_as(&table->upper, instance, "/", table->has_root_status ? &table->root_status : NULL);
    table->vfs.proc.instance = instance;
    return error;
}

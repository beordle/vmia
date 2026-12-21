// Runtime-injected guest GPU driver mount (core/fs/gpu_driver.h).

#include "gpu_driver.h"
#include "kernfs.h"
#include "../abi_wire.h"
#include "../linux_errno.h"

#include <stdlib.h>
#include <string.h>

static const char glvnd_icd_json[] =
    "{\n"
    "    \"file_format_version\" : \"1.0.0\",\n"
    "    \"ICD\" : {\n"
    "        \"library_path\" : \"/usr/lib/vmia/libEGL_vmia.so.0\"\n"
    "    }\n"
    "}\n";

static const char vulkan_icd_manifest_json[] =
    "{\n"
    "    \"file_format_version\" : \"1.0.0\",\n"
    "    \"ICD\" : {\n"
    "        \"library_path\" : \"/usr/lib/vmia/libvulkan_vmia.so\",\n"
    "        \"api_version\" : \"1.1.0\"\n"
    "    }\n"
    "}\n";

static int glvnd_json_open(void *source, uint64_t kflags, GuestFdResource *out) {
    (void)source;
    size_t len = sizeof(glvnd_icd_json) - 1;
    char *copy = malloc(len);
    if (!copy) return -LINUX_ENOMEM;
    memcpy(copy, glvnd_icd_json, len);
    KernelOpened opened;
    int error = kernel_blob_open(NULL, NULL, copy, len, 4096u, LINUX_TMPFS_MAGIC, kflags, &opened);
    if (!error) *out = opened.resource;
    return error;
}

static int vulkan_json_open(void *source, uint64_t kflags, GuestFdResource *out) {
    (void)source;
    size_t len = sizeof(vulkan_icd_manifest_json) - 1;
    char *copy = malloc(len);
    if (!copy) return -LINUX_ENOMEM;
    memcpy(copy, vulkan_icd_manifest_json, len);
    KernelOpened opened;
    int error = kernel_blob_open(NULL, NULL, copy, len, 4096u, LINUX_TMPFS_MAGIC, kflags, &opened);
    if (!error) *out = opened.resource;
    return error;
}

// Snapshots (refactor/11-snapshot.md): a manifest is the runtime's, made at every start with the
// GPU; a restore without one goes on without it (KernelFsSnapshot.supplied).
static int manifest_snapshot(void *source, KernelFsSnapshot *out) {
    (void)source;
    strcpy(out->kind, "gpu-driver");
    out->supplied = 1;
    return 0;
}

static int write_tmpfs_file(KernelTmpFs *fs, const char *name, const uint8_t *data, size_t size) {
    KernelOpened opened;
    int error = kernel_tmpfs_ops.open(fs, (KernelFsNode){0}, name,
                                      KOPEN_WRONLY | KOPEN_CREAT | KOPEN_TRUNC, 0755u, NULL, &opened);
    if (error) return error;
    size_t written = 0;
    while (written < size) {
        int64_t n = opened.resource.ops->pwrite(opened.resource.metadata, data + written,
                                                size - written, (int64_t)written);
        if (n < 0) {
            error = (int)n;
            break;
        }
        if (n == 0) {
            error = -LINUX_EIO;
            break;
        }
        written += (size_t)n;
    }
    kernel_opened_release(&opened);
    return error;
}

static int populate_if_empty(KernelTmpFs *fs, const KernelGpuDriverBlobs *blobs) {
    KernelStat st;
    if (kernel_tmpfs_ops.stat(fs, (KernelFsNode){0}, "libEGL.so.1", 0, &st) == 0) return 0;

    int error = write_tmpfs_file(fs, "libEGL.so.1", blobs->egl_bytes, blobs->egl_size);
    if (error) return error;
    error = write_tmpfs_file(fs, "libGLESv2.so.2", blobs->glesv2_bytes, blobs->glesv2_size);
    if (error) return error;
    if (blobs->vulkan_icd_bytes && blobs->vulkan_icd_size) {
        error = write_tmpfs_file(fs, "libvulkan_vmia.so", blobs->vulkan_icd_bytes, blobs->vulkan_icd_size);
        if (error) return error;
    }
    if (blobs->gl_bytes && blobs->gl_size) {
        error = write_tmpfs_file(fs, "libGL.so.1", blobs->gl_bytes, blobs->gl_size);
        if (error) return error;
        error = kernel_tmpfs_ops.symlink(fs, "libGL.so.1", (KernelFsNode){0}, "libGL.so", NULL);
        if (error && error != -LINUX_EEXIST) return error;
        error = kernel_tmpfs_ops.symlink(fs, "libGL.so.1", (KernelFsNode){0}, "libGLX.so.0", NULL);
        if (error && error != -LINUX_EEXIST) return error;
    }

    static const struct {
        const char *link;
        const char *target;
    } links[] = {
        {"libEGL.so", "libEGL.so.1"},
        {"libEGL_vmia.so.0", "libEGL.so.1"},
        {"libGLESv2.so", "libGLESv2.so.2"},
    };
    for (size_t i = 0; i < sizeof(links) / sizeof(links[0]); ++i) {
        error = kernel_tmpfs_ops.symlink(fs, links[i].target, (KernelFsNode){0}, links[i].link, NULL);
        if (error && error != -LINUX_EEXIST) return error;
    }
    return 0;
}

int kernel_gpu_driver_mount(KernelGpuDriverMount *mount, const KernelGpuDriverBlobs *blobs,
                            struct Instance *instance, KernelFiles *files) {
    memset(mount, 0, sizeof(*mount));
    if (!blobs || !blobs->egl_bytes || !blobs->egl_size || !blobs->glesv2_bytes || !blobs->glesv2_size)
        return -LINUX_EINVAL;
    mount->blobs = *blobs;

    int error = kernel_tmpfs_attach(&mount->lib_dir, instance, "/usr/lib/vmia");
    if (error) return error;
    mount->lib_dir.block = files->block;
    kernel_tmpfs_supply(&mount->lib_dir);

    error = populate_if_empty(&mount->lib_dir, blobs);
    if (error) {
        kernel_tmpfs_process_exit(&mount->lib_dir);
        return error;
    }

    if (!kernel_files_mount(files, "/usr/lib/vmia", &kernel_tmpfs_ops, &mount->lib_dir, (KernelFsNode){0},
                            KERNEL_MOUNT_READ_ONLY)) {
        kernel_tmpfs_process_exit(&mount->lib_dir);
        return -LINUX_ENOMEM;
    }

    mount->glvnd_json = (KernelFileMount){.open = glvnd_json_open, .snapshot = manifest_snapshot, .source = NULL};
    if (!kernel_files_mount(files, "/usr/share/glvnd/egl_vendor.d/10_vmia.json", &kernel_filemount_ops,
                            &mount->glvnd_json, (KernelFsNode){0}, KERNEL_MOUNT_READ_ONLY)) {
        kernel_tmpfs_process_exit(&mount->lib_dir);
        return -LINUX_ENOMEM;
    }

    if (blobs->vulkan_icd_bytes && blobs->vulkan_icd_size) {
        mount->vulkan_icd_json = (KernelFileMount){.open = vulkan_json_open, .snapshot = manifest_snapshot, .source = NULL};
        if (!kernel_files_mount(files, "/usr/share/vulkan/icd.d/vmia_icd.json", &kernel_filemount_ops,
                                &mount->vulkan_icd_json, (KernelFsNode){0}, KERNEL_MOUNT_READ_ONLY)) {
            kernel_tmpfs_process_exit(&mount->lib_dir);
            return -LINUX_ENOMEM;
        }
    }

    mount->mounted = 1;
    return 0;
}

int kernel_gpu_driver_join(KernelGpuDriverMount *mount, struct Instance *instance) {
    if (!mount->mounted) return 0;
    int error = kernel_tmpfs_attach(&mount->lib_dir, instance, "/usr/lib/vmia");
    if (error) return error;
    kernel_tmpfs_supply(&mount->lib_dir);
    return populate_if_empty(&mount->lib_dir, &mount->blobs);
}

void kernel_gpu_driver_exit(KernelGpuDriverMount *mount) {
    if (mount->mounted) kernel_tmpfs_process_exit(&mount->lib_dir);
}

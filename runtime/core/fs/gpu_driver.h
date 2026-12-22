#ifndef ELF_RUNTIME_CORE_FS_GPU_DRIVER_H
#define ELF_RUNTIME_CORE_FS_GPU_DRIVER_H

// Runtime-injected, zero-intrusion guest GPU driver mount (refactor/42-gles.md):
//
// When --gpu is enabled, core mounts an instance-shared read-only tmpfs at /usr/lib/vmia holding
// the zero-libc libEGL.so.1 and libGLESv2.so.2 drivers (plus libEGL.so, libGLESv2.so, and
// libEGL_vmia.so.0 symlinks), and mounts the standard Khronos libglvnd EGL vendor ICD manifest at
// /usr/share/glvnd/egl_vendor.d/10_vmia.json. Neither the guest rootfs directory nor a rootfs pack
// is modified on disk.
//
// A snapshot records these mounts as supplied (KernelFsSnapshot.supplied), not their files: they are
// the runtime's, made anew at every start with the GPU. A restore without a GPU (a native `vmia
// restore` of the browser page's shell) goes on without them; a process that holds one of the
// drivers open or mapped is not saved (refactor/11-snapshot.md).

#include "core/fd/files.h"
#include "core/fs/filemount.h"
#include "core/fs/tmpfs.h"

#include <stddef.h>
#include <stdint.h>

struct Instance;

typedef struct {
    const uint8_t *egl_bytes;
    size_t egl_size;
    const uint8_t *glesv2_bytes;
    size_t glesv2_size;
    // Optional bare-syscall Khronos Vulkan 1.1 ICD (libvulkan_vmia.so).
    const uint8_t *vulkan_icd_bytes;
    size_t vulkan_icd_size;
    // Optional bare-syscall X11 GLX 1.4 / desktop OpenGL bridge (libGL.so.1).
    const uint8_t *gl_bytes;
    size_t gl_size;
} KernelGpuDriverBlobs;

typedef struct {
    KernelTmpFs lib_dir;
    KernelFileMount glvnd_json;
    KernelFileMount vulkan_icd_json;
    KernelGpuDriverBlobs blobs;
    int mounted;
} KernelGpuDriverMount;

// Populates (if not already present in the instance) and mounts /usr/lib/vmia and
// /usr/share/glvnd/egl_vendor.d/10_vmia.json read-only into `files`. Returns 0 or a negative Linux
// errno.
int kernel_gpu_driver_mount(KernelGpuDriverMount *mount, const KernelGpuDriverBlobs *blobs,
                            struct Instance *instance, KernelFiles *files);

// Joins the mount's tmpfs to `instance` when the process joins an instance after table creation.
int kernel_gpu_driver_join(KernelGpuDriverMount *mount, struct Instance *instance);

// Releases this process's handle to the tmpfs on exit.
void kernel_gpu_driver_exit(KernelGpuDriverMount *mount);

#endif

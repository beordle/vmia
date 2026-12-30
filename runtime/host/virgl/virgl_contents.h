#ifndef ELF_RUNTIME_HOST_VIRGL_VIRGL_CONTENTS_H
#define ELF_RUNTIME_HOST_VIRGL_VIRGL_CONTENTS_H

// What virglrenderer's resources hold (HostGpu.image_size, read and write; refactor/63-gpu-snapshot.md,
// section 4). Its own transfers write a resource as the guest's do; they do not read every one on GLES,
// and say nothing where they cannot, so textures are read by the host's GL (HostGlContexts.read_texture).

#include <stdint.h>

#include "host/virgl/host_gpu_virgl.h"

int64_t virgl_image_size(const HostGlContexts *gl, uint32_t resource, uint32_t level);
int virgl_image_read(const HostGlContexts *gl, uint32_t resource, uint32_t level, uint32_t layer, void *out,
                     uint64_t size, uint64_t *place);
int virgl_image_write(const HostGlContexts *gl, uint32_t resource, uint32_t level, uint32_t layer, const void *bytes,
                      uint64_t size, uint64_t place);

#endif

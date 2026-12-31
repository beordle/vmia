#ifndef ELF_RUNTIME_HOST_VIRGL_HOST_GPU_VIRGL_H
#define ELF_RUNTIME_HOST_VIRGL_HOST_GPU_VIRGL_H

// The GPU of an instance (core/host_gpu.h) on virglrenderer (third_party/virglrenderer), which runs
// the guest's virgl command streams on GLES contexts the host gives (refactor/41-gpu.md, section 3).
// Every host whose GPU is a GLES has the same backend: the WebAssembly host's GLES is the page's
// WebGL2 (host/wasm/gl.c), ANGLE's would be macOS's and Windows'. virglrenderer's state is global:
// one GPU in a process.

#include <stdint.h>

#include "core/host_gpu.h"

// A host's GLES contexts. A context is an id other than 0.
typedef struct {
    void *ctx;
    // A context of GLES `major`.`minor` or later, sharing its objects with every other context of
    // these when `shared`; 0 when there is none.
    uintptr_t (*create)(void *ctx, int major, int minor, int shared);
    void (*destroy)(void *ctx, uintptr_t context);
    // Makes `context` the current one (0: none). Returns 0 or a negative errno.
    int (*make_current)(void *ctx, uintptr_t context);
    // `texture` (GL's name) holds what a compositor shows of virtio-gpu resource `resource`, its
    // first row the top one: the display presents the resource from it, with no copy through the
    // guest. 0: the resource is gone. NULL when the host's display shows no GPU resources.
    void (*show_texture)(void *ctx, uint32_t texture, uint32_t resource);
    // Buffer `buffer`'s bytes (GL's name; made by glBufferStorage, `size` zeroed bytes) are those at
    // `bytes`, which the guest writes and reads while GL uses the buffer: a command reads what
    // they hold when it is given, and finds what GL wrote there. NULL `bytes`: no more. NULL when the
    // host cannot, and the guest's driver is told so.
    void (*buffer_memory)(void *ctx, uint32_t buffer, void *bytes, uint64_t size);
    // Layer `layer` (a cube's face, a 3D texture's slice) of level `level` of `texture` (GL's name): the
    // `size` bytes glTexSubImage* or glCompressedTexSubImage* takes for it, rows packed. No context's state
    // changes. Returns 0 or a negative errno, never bytes it is not sure of. NULL: textures are not read here.
    int (*read_texture)(void *ctx, uint32_t texture, uint32_t level, uint32_t layer, void *out, uint64_t size);
    // Fills such a layer of a GL_DEPTH32F_STENCIL8 texture, for a GLES that takes no bytes of it: a float and
    // 32 bits with the stencil in the low 8, for each texel. NULL: glTexSubImage* does.
    int (*write_depth)(void *ctx, uint32_t texture, uint32_t level, uint32_t layer, const void *bytes, uint64_t size);
    // How many fences (glFenceSync) are done so far, of all contexts: while it is the same, asking for
    // each, which takes a change of context, finds nothing new. NULL: they are asked for every time.
    uint32_t (*fences_done)(void *ctx);
} HostGlContexts;

// Starts virglrenderer on `gl`, which must stay valid until host_gpu_virgl_stop. Returns the GPU,
// or NULL when there is none, with why in `why`.
const HostGpu *host_gpu_virgl_start(const HostGlContexts *gl, char *why, unsigned why_size);
void host_gpu_virgl_stop(void);

#endif

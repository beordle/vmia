#ifndef ELF_RUNTIME_HOST_WASM_GL_H
#define ELF_RUNTIME_HOST_WASM_GL_H

// The WebAssembly host's GLES: the embedder's WebGL2 (embed/web/gl.mjs), imports of the module
// "gl" (refactor/41-gpu.md, section 3). virglrenderer (host/virgl) renders on its contexts.

#include "host/gles/host_gles.h"
#include "host/virgl/host_gpu_virgl.h"

const HostGlContexts *wasm_gl_contexts(void);
const HostGlesApi *wasm_gles_api(void);
// Returns 1 if the JS embedder supplied a live WebGPU/WebGL2 backend, 0 in headless Node.
int wasm_gl_available(void);

#endif

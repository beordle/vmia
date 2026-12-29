// Upstream's src/vrend/vrend_blitter.c, as it is (UPSTREAM.txt), with its GLES shaders for GLES 3.0.
//
// Upstream writes them in GLSL ES 3.10 whatever the context is, and the GL here is WebGL2
// (embed/web/gl.mjs), which takes 3.00 at most. Their bodies are GLSL ES 3.00 as they are, but for
// those that sample a multisampled texture, which GLES 3.0 does not have and nothing asks for.
#include "port.h"
#include "src/vrend/vrend_blitter.h"
#undef FS_HEADER_GLES
#define FS_HEADER_GLES "#version 300 es\n// Blitter\n%sprecision mediump float;\n"
#undef HEADER_GLES
#define HEADER_GLES "#version 300 es\n// Blitter\nprecision mediump float;\n"
#include "src/vrend/vrend_blitter.c"

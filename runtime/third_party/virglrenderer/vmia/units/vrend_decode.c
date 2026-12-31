// Upstream's src/vrend/vrend_decode.c, as it is (UPSTREAM.txt).
#include "port.h"
#if defined(__wasi__)
#include "src/vrend/vrend_renderer.h"
// Upstream asks for GL's error after every command it decoded, and, built without CHECK_GL_ERRORS,
// only warns of one, which vmia does not show (host/virgl/host_gpu_virgl.c, log_message). On WebGL the
// question waits until the GPU has done all it was given (embed/web/gl_state.mjs), half a second where
// it is behind, and meanwhile nothing else of the instance that needs the device's lock runs. So here
// it is not asked. The browser's console has the errors.
#define vrend_check_no_error(ctx) ((void)(ctx), true)
#endif
#include "src/vrend/vrend_decode.c"

// Upstream's src/vrend/vrend_decode.c, as it is (UPSTREAM.txt).
#include "port.h"
#if defined(__wasi__)
#include "src/vrend/vrend_renderer.h"
// Upstream asks for GL's error after every command it decoded, and, built without CHECK_GL_ERRORS,
// only logs one. On WebGL the question waits for another process (embed/web/gl_state.mjs), at every
// draw: here it is asked once in many commands, so an error is still logged, a little later.
static bool check_no_error_seldom(struct vrend_context *ctx) {
    enum { COMMANDS = 1 << 14 };
    static unsigned commands;
    return ++commands % COMMANDS || vrend_check_no_error(ctx);
}
#define vrend_check_no_error(ctx) check_no_error_seldom(ctx)
#endif
#include "src/vrend/vrend_decode.c"

// libepoxy's questions about the current GL context (epoxy/gl.h), answered from the context's own
// strings as libepoxy answers them.

#include "epoxy/gl.h"

#include <stdio.h>
#include <string.h>

bool epoxy_is_desktop_gl(void) {
    const char *version = (const char *)glGetString(GL_VERSION);
    return version && strncmp(version, "OpenGL ES", 9) != 0;
}

int epoxy_gl_version(void) {
    const char *version = (const char *)glGetString(GL_VERSION);
    if (!version) return 0;
    while (*version && (*version < '0' || *version > '9')) ++version; // "OpenGL ES 3.0 ..."
    int major = 0, minor = 0;
    if (sscanf(version, "%d.%d", &major, &minor) != 2) return 0;
    return major * 10 + minor;
}

bool epoxy_has_gl_extension(const char *extension) {
    GLint count = 0;
    glGetIntegerv(GL_NUM_EXTENSIONS, &count);
    for (GLint index = 0; index < count; ++index) {
        const char *name = (const char *)glGetStringi(GL_EXTENSIONS, (GLuint)index);
        if (name && !strcmp(name, extension)) return true;
    }
    return false;
}

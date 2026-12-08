// libepoxy's interface as virglrenderer uses it (UPSTREAM.txt): the GL of the generated header, and
// the three questions it asks of the current context, which vmia/epoxy.c answers from GL itself.
// A host's GL provides the commands: in vmia.wasm, imports of the module "gl" (host/wasm/gl.mjs).
#ifndef VMIA_EPOXY_GL_H
#define VMIA_EPOXY_GL_H

#include <stdbool.h>

#if defined(__wasm__)
#define VMIA_GL_IMPORT(name) __attribute__((import_module("gl"), import_name(#name)))
#else
#define VMIA_GL_IMPORT(name)
#endif
#define GLAPIENTRY
#define APIENTRY

#include "gl_generated.h"

bool epoxy_has_gl_extension(const char *extension);
// The version as 10 * major + minor, as libepoxy gives it.
int epoxy_gl_version(void);
bool epoxy_is_desktop_gl(void);

#endif

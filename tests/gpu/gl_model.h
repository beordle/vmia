#ifndef VMIA_TESTS_GPU_GL_MODEL_H
#define VMIA_TESTS_GPU_GL_MODEL_H

// An OpenGL ES 3.0 that draws nothing: it keeps the state the renderer sets, and at each draw and
// clear writes down all of it that the result depends on, objects by what they are and not by
// their names. Two renderers that write the same draw the same.

#include "host/virgl/host_gpu_virgl.h"

extern const HostGlContexts gl_model;

// Forgets every context, object and event.
void gl_model_reset(void);
// The textures and buffers made from here on are resources, in their order, or the renderer's own.
void gl_model_resources(int on);

typedef struct {
    char **events; // malloc'd strings
    int count, room;
} GlEvents;
// The events since the last call: the caller's.
GlEvents gl_model_events(void);
void gl_events_free(GlEvents *events);

#endif

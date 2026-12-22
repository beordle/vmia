#ifndef ELF_RUNTIME_GUEST_GLES_INTERNAL_H
#define ELF_RUNTIME_GUEST_GLES_INTERNAL_H

#include <stdint.h>

typedef struct VmiaGlesCtx VmiaGlesCtx;

VmiaGlesCtx *vmia_gles_ctx_create(void);
void vmia_gles_ctx_destroy(VmiaGlesCtx *ctx);
int vmia_gles_ctx_make_current(VmiaGlesCtx *ctx);
void vmia_gles_ctx_flush(VmiaGlesCtx *ctx);
void vmia_gles_set_default_fbo(uint32_t fbo);
void vmia_gles_set_viewport_hook(void (*fn)(int32_t w, int32_t h));
int vmia_gles_export_rb_dmabuf(uint32_t rb_id, int32_t w, int32_t h);
int vmia_gles_ctx_lost(void);
void *vmia_gles_lookup_proc(const char *name);

void glFinish(void);
void glGenFramebuffers(int32_t n, uint32_t *names);
void glDeleteFramebuffers(int32_t n, const uint32_t *names);
void glBindFramebuffer(uint32_t target, uint32_t name);
void glGenRenderbuffers(int32_t n, uint32_t *names);
void glDeleteRenderbuffers(int32_t n, const uint32_t *names);
void glBindRenderbuffer(uint32_t target, uint32_t name);
void glRenderbufferStorage(uint32_t target, uint32_t fmt, int32_t w, int32_t h);
void glFramebufferRenderbuffer(uint32_t target, uint32_t att, uint32_t rbt, uint32_t rb);

#endif

#ifndef ELF_RUNTIME_GUEST_GLES_INTERNAL_H
#define ELF_RUNTIME_GUEST_GLES_INTERNAL_H

#include <stdint.h>

typedef struct VmiaGlesCtx VmiaGlesCtx;

VmiaGlesCtx *vmia_gles_ctx_create(void);
void vmia_gles_ctx_destroy(VmiaGlesCtx *ctx);
int vmia_gles_ctx_make_current(VmiaGlesCtx *ctx);
void vmia_gles_ctx_flush(VmiaGlesCtx *ctx);
int vmia_gles_ctx_lost(void);
void *vmia_gles_lookup_proc(const char *name);

#endif

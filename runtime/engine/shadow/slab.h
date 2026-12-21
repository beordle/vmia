#ifndef VMIA_ENGINE_SHADOW_SLAB_H
#define VMIA_ENGINE_SHADOW_SLAB_H

// Fixed-size chunked slab allocator with an intrusive freelist for hot shadow-engine records
// (X86Block, DirectPatch, etc.). Callers hold the engine lock; chunks are freed wholesale on reset
// or teardown (shadow_slab_destroy). Zero host dependencies; shared by all shadow engines.

#include <stddef.h>
#include <stdlib.h>

enum { SHADOW_SLAB_CHUNK_BYTES = 65536 };

typedef struct {
    void *chunks;
    void *free_list;
    char *cur;
    char *end;
} ShadowSlab;

static inline void *shadow_slab_alloc(ShadowSlab *slab, size_t elem_size) {
    if (slab->free_list) {
        void *p = slab->free_list;
        slab->free_list = *(void **)p;
        return p;
    }
    if (!slab->cur || (size_t)(slab->end - slab->cur) < elem_size) {
        char *chunk = malloc(SHADOW_SLAB_CHUNK_BYTES);
        if (!chunk) return NULL;
        *(void **)chunk = slab->chunks;
        slab->chunks = chunk;
        slab->cur = chunk + 16;
        slab->end = chunk + SHADOW_SLAB_CHUNK_BYTES;
    }
    void *p = slab->cur;
    slab->cur += elem_size;
    return p;
}

static inline void shadow_slab_free(ShadowSlab *slab, void *p) {
    *(void **)p = slab->free_list;
    slab->free_list = p;
}

static inline void shadow_slab_destroy(ShadowSlab *slab) {
    void *c = slab->chunks;
    while (c) {
        void *next = *(void **)c;
        free(c);
        c = next;
    }
    slab->chunks = slab->free_list = NULL;
    slab->cur = slab->end = NULL;
}

#endif

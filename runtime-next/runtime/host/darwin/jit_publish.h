#ifndef ELF_RUNTIME_MACOS_JIT_PUBLISH_H
#define ELF_RUNTIME_MACOS_JIT_PUBLISH_H

#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <string.h>

static inline void jit_publish(void *destination, const void *source, size_t size) {
    pthread_jit_write_protect_np(0);
    memcpy(destination, source, size);
    sys_icache_invalidate(destination, size);
    pthread_jit_write_protect_np(1);
}

#endif

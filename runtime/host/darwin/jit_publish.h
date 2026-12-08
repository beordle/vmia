#ifndef ELF_RUNTIME_MACOS_JIT_PUBLISH_H
#define ELF_RUNTIME_MACOS_JIT_PUBLISH_H

#include "host_abilities.h"

#include <libkern/OSCacheControl.h>
#include <string.h>

// Writes code into MAP_JIT memory: only where the host generates code (host_abilities.h).
static inline void jit_publish(void *destination, const void *source, size_t size) {
    darwin_jit_write_protect(0);
    memcpy(destination, source, size);
    sys_icache_invalidate(destination, size);
    darwin_jit_write_protect(1);
}

#endif

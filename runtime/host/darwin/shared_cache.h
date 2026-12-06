#ifndef VMIA_DARWIN_SHARED_CACHE_H
#define VMIA_DARWIN_SHARED_CACHE_H

#include "core/guest.h"

int darwin_shared_cache_map(GuestMemory *memory, const uint64_t args[6], uint64_t *base);

#endif

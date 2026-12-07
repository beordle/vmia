#ifndef VMIA_DARWIN_SHARED_CACHE_H
#define VMIA_DARWIN_SHARED_CACHE_H

#include "core/guest.h"
#include "abi/darwin/cache.h"

int darwin_shared_cache_map(GuestMemory *memory, const CacheFile *files, size_t file_count,
                            uint64_t mappings, size_t mapping_count, uint64_t *base);

#endif

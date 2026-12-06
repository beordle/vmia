#ifndef VMIA_GUEST_DARWIN_CACHE_H
#define VMIA_GUEST_DARWIN_CACHE_H

#include <stddef.h>
#include <stdint.h>

// Wire layouts of shared_region_map_and_slide_2_np on AArch64.
typedef struct {
    int32_t fd;
    uint32_t mapping_count;
    uint32_t max_slide;
} CacheFile;

typedef struct {
    uint64_t address, size, file_offset, slide_size, slide_address;
    uint32_t max_prot, init_prot;
} CacheMapping;

typedef uint64_t (*DarwinCacheSign)(uint64_t address, uint64_t modifier, int data_key);

int darwin_cache_rebase_v5(unsigned char *segment, size_t size, const unsigned char *info, size_t info_size,
                           uint64_t first, uintptr_t mapped, uint64_t span, DarwinCacheSign sign);

#endif

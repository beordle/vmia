#ifndef VMIA_GUEST_DARWIN_CACHE_H
#define VMIA_GUEST_DARWIN_CACHE_H

#include <stddef.h>
#include <stdint.h>

enum { DARWIN_CACHE_MAX_MAPPINGS = 512 };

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

// Prefix of the dyld cache header and a record in its on-disk mapping table.
typedef struct {
    char magic[16];
    uint32_t mapping_offset, mapping_count, images_offset, images_count;
    uint64_t dyld_base, signature_offset, signature_size;
} DarwinCacheFileHeader;

typedef struct {
    uint64_t address, size, file_offset;
    uint32_t max_prot, init_prot;
} DarwinCacheFileMapping;

int darwin_cache_text_mapping(const CacheMapping *request, const DarwinCacheFileMapping *mappings,
                               size_t count, uint64_t signature_offset);

typedef uint64_t (*DarwinCacheSign)(uint64_t address, uint64_t modifier, int data_key);
typedef unsigned char *(*DarwinCachePageAt)(void *ctx, uint64_t byte_offset);

int darwin_cache_rebase_v5(unsigned char *segment, size_t size, const unsigned char *info, size_t info_size,
                           uint64_t first, uintptr_t mapped, uint64_t span, DarwinCacheSign sign);
int darwin_cache_rebase_v5_range(unsigned char *segment, size_t size, const unsigned char *info, size_t info_size,
                                 uint64_t first, uintptr_t mapped, uint64_t span,
                                 uint32_t page_begin, uint32_t page_end, DarwinCacheSign sign);
int darwin_cache_v5_page_count(size_t size, const unsigned char *info, size_t info_size,
                               uint64_t first, uint64_t span, uint32_t *out_page_count);
int darwin_cache_rebase_v5_pages(DarwinCachePageAt page_at, void *ctx, size_t size,
                                 const unsigned char *info, size_t info_size,
                                 uint64_t first, uintptr_t mapped, uint64_t span, DarwinCacheSign sign);
int darwin_cache_rebase_v5_page(unsigned char *page_buf, size_t page_size, uint32_t page_index,
                                const unsigned char *info, size_t info_size,
                                uint64_t first, uintptr_t mapped, uint64_t span, DarwinCacheSign sign);

#endif

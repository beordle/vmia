#include "cache.h"
#include "core/linux_errno.h"

#include <string.h>

typedef struct {
    uint32_t version, page_size, page_count;
    uint64_t value_add;
    uint16_t page_start[];
} CacheSlideV5;

_Static_assert(sizeof(CacheFile) == 12, "Darwin shared_file_np");
_Static_assert(sizeof(CacheMapping) == 48, "Darwin shared_file_mapping_slide_np");
_Static_assert(sizeof(DarwinCacheFileHeader) == 56 && sizeof(DarwinCacheFileMapping) == 32,
               "dyld shared cache mapping table");
_Static_assert(offsetof(CacheSlideV5, page_start) == 24, "dyld cache v5 slide info");

int darwin_cache_text_mapping(const CacheMapping *request, const DarwinCacheFileMapping *mappings,
                               size_t count, uint64_t signature_offset) {
    enum { WRITE = 2, EXECUTE = 4 };
    if (!request->size || !(request->init_prot & EXECUTE) ||
        ((request->max_prot | request->init_prot) & WRITE) || request->slide_size ||
        request->file_offset > signature_offset || request->size > signature_offset - request->file_offset) return 0;
    for (size_t i = 0; i < count; ++i) {
        const DarwinCacheFileMapping *record = &mappings[i];
        if (!(record->init_prot & EXECUTE) || ((record->max_prot | record->init_prot) & WRITE) ||
            request->address < record->address || request->file_offset < record->file_offset) continue;
        uint64_t displacement = request->file_offset - record->file_offset;
        if (request->address - record->address == displacement && displacement < record->size &&
            request->size <= record->size - displacement) return 1;
    }
    return 0;
}

int darwin_cache_rebase_v5_page(unsigned char *page_buf, size_t page_size, uint32_t page_index,
                                const unsigned char *info, size_t info_size,
                                uint64_t first, uintptr_t mapped, uint64_t span, DarwinCacheSign sign) {
    CacheSlideV5 header;
    const size_t prefix = offsetof(CacheSlideV5, page_start);
    if (info_size < prefix) return -LINUX_ENOEXEC;
    memcpy(&header, info, prefix);
    if (header.version != 5 || header.page_size != page_size ||
        header.page_count > (info_size - prefix) / sizeof(uint16_t) ||
        page_index >= header.page_count || header.value_add < first ||
        header.value_add - first >= span)
        return -LINUX_ENOEXEC;
    uint16_t start_offset;
    memcpy(&start_offset, info + prefix + page_index * sizeof(start_offset), sizeof(start_offset));
    if (start_offset == UINT16_MAX) return 0;
    size_t offset = start_offset;
    for (;;) {
        if (offset > header.page_size - sizeof(uint64_t)) return -LINUX_ENOEXEC;
        unsigned char *location = page_buf + offset;
        uint64_t word;
        memcpy(&word, location, sizeof(word));
        uint64_t target_off = header.value_add - first + (word & ((UINT64_C(1) << 34) - 1));
        if (target_off >= span) return -LINUX_ENOEXEC;
        uint64_t target = mapped + target_off;
        if (word >> 63) {
            uint64_t diversity = (word >> 34) & 0xffff;
            uint64_t modifier = diversity;
            if (word & (UINT64_C(1) << 50))
                modifier = ((uintptr_t)location & UINT64_C(0x0000ffffffffffff)) | (diversity << 48);
            target = sign(target, modifier, (word >> 51) & 1);
        } else {
            target |= ((word >> 34) & 0xff) << 56;
        }
        memcpy(location, &target, sizeof(target));
        size_t next = (size_t)((word >> 52) & 0x7ff);
        if (!next) break;
        offset += next * sizeof(uint64_t);
    }
    return 0;
}

int darwin_cache_rebase_v5_pages(DarwinCachePageAt page_at, void *ctx, size_t size,
                                 const unsigned char *info, size_t info_size,
                                 uint64_t first, uintptr_t mapped, uint64_t span, DarwinCacheSign sign) {
    CacheSlideV5 header;
    const size_t prefix = offsetof(CacheSlideV5, page_start);
    if (info_size < prefix) return -LINUX_ENOEXEC;
    memcpy(&header, info, prefix);
    if (header.version != 5 || (header.page_size != 4096 && header.page_size != 16384) ||
        header.page_count > (info_size - prefix) / sizeof(uint16_t) ||
        header.page_count > size / header.page_size || header.value_add < first ||
        header.value_add - first >= span)
        return -LINUX_ENOEXEC;
    for (uint32_t page = 0; page < header.page_count; ++page) {
        uint16_t start_offset;
        memcpy(&start_offset, info + prefix + page * sizeof(start_offset), sizeof(start_offset));
        if (start_offset == UINT16_MAX) continue;
        size_t offset = start_offset;
        unsigned char *start = page_at(ctx, (uint64_t)page * header.page_size);
        if (!start) return -LINUX_EFAULT;
        for (;;) {
            if (offset > header.page_size - sizeof(uint64_t)) return -LINUX_ENOEXEC;
            unsigned char *location = start + offset;
            uint64_t word;
            memcpy(&word, location, sizeof(word));
            uint64_t target_off = header.value_add - first + (word & ((UINT64_C(1) << 34) - 1));
            if (target_off >= span) return -LINUX_ENOEXEC;
            uint64_t target = mapped + target_off;
            if (word >> 63) {
                uint64_t diversity = (word >> 34) & 0xffff;
                uint64_t modifier = diversity;
                if (word & (UINT64_C(1) << 50))
                    modifier = ((uintptr_t)location & UINT64_C(0x0000ffffffffffff)) | (diversity << 48);
                target = sign(target, modifier, (word >> 51) & 1);
            } else {
                target |= ((word >> 34) & 0xff) << 56;
            }
            memcpy(location, &target, sizeof(target));
            size_t next = (size_t)((word >> 52) & 0x7ff);
            if (!next) break;
            offset += next * sizeof(uint64_t);
        }
    }
    return 0;
}

static unsigned char *linear_page_at(void *ctx, uint64_t byte_offset) {
    return (unsigned char *)ctx + byte_offset;
}

int darwin_cache_v5_page_count(size_t size, const unsigned char *info, size_t info_size,
                               uint64_t first, uint64_t span, uint32_t *out_page_count) {
    CacheSlideV5 header;
    const size_t prefix = offsetof(CacheSlideV5, page_start);
    if (info_size < prefix) return -LINUX_ENOEXEC;
    memcpy(&header, info, prefix);
    if (header.version != 5 || (header.page_size != 4096 && header.page_size != 16384) ||
        header.page_count > (info_size - prefix) / sizeof(uint16_t) ||
        header.page_count > size / header.page_size || header.value_add < first ||
        header.value_add - first >= span)
        return -LINUX_ENOEXEC;
    *out_page_count = header.page_count;
    return 0;
}

int darwin_cache_rebase_v5_range(unsigned char *segment, size_t size, const unsigned char *info, size_t info_size,
                                 uint64_t first, uintptr_t mapped, uint64_t span,
                                 uint32_t page_begin, uint32_t page_end, DarwinCacheSign sign) {
    CacheSlideV5 header;
    const size_t prefix = offsetof(CacheSlideV5, page_start);
    if (info_size < prefix) return -LINUX_ENOEXEC;
    memcpy(&header, info, prefix);
    if (header.version != 5 || (header.page_size != 4096 && header.page_size != 16384) ||
        header.page_count > (info_size - prefix) / sizeof(uint16_t) ||
        header.page_count > size / header.page_size || header.value_add < first ||
        header.value_add - first >= span)
        return -LINUX_ENOEXEC;
    if (page_end > header.page_count) page_end = header.page_count;
    const uint64_t base_off = header.value_add - first;
    const uint64_t page_size = header.page_size;
    const uint64_t limit = page_size - sizeof(uint64_t);
    for (uint32_t page = page_begin; page < page_end; ++page) {
        uint16_t start_offset;
        memcpy(&start_offset, info + prefix + (size_t)page * sizeof(start_offset), sizeof(start_offset));
        if (start_offset == UINT16_MAX) continue;
        size_t offset = start_offset;
        unsigned char *start = segment + (uint64_t)page * page_size;
        for (;;) {
            if (offset > limit) return -LINUX_ENOEXEC;
            unsigned char *location = start + offset;
            uint64_t word;
            memcpy(&word, location, sizeof(word));
            uint64_t target_off = base_off + (word & ((UINT64_C(1) << 34) - 1));
            if (target_off >= span) return -LINUX_ENOEXEC;
            uint64_t target = mapped + target_off;
            if (word >> 63) {
                uint64_t diversity = (word >> 34) & 0xffff;
                uint64_t modifier = diversity;
                if (word & (UINT64_C(1) << 50))
                    modifier = ((uintptr_t)location & UINT64_C(0x0000ffffffffffff)) | (diversity << 48);
                if (sign) {
                    target = sign(target, modifier, (word >> 51) & 1);
                } else {
#if defined(__aarch64__) && defined(__APPLE__)
                    if ((word >> 51) & 1)
                        __asm__ volatile(".arch armv8.3-a\n\tpacda %0, %1" : "+r"(target) : "r"(modifier));
                    else
                        __asm__ volatile(".arch armv8.3-a\n\tpacia %0, %1" : "+r"(target) : "r"(modifier));
#else
                    return -LINUX_ENOEXEC;
#endif
                }
            } else {
                target |= ((word >> 34) & 0xff) << 56;
            }
            memcpy(location, &target, sizeof(target));
            size_t next = (size_t)((word >> 52) & 0x7ff);
            if (!next) break;
            offset += next * sizeof(uint64_t);
        }
    }
    return 0;
}

int darwin_cache_rebase_v5(unsigned char *segment, size_t size, const unsigned char *info, size_t info_size,
                           uint64_t first, uintptr_t mapped, uint64_t span,
                           DarwinCacheSign sign) {
    return darwin_cache_rebase_v5_pages(linear_page_at, segment, size, info, info_size, first, mapped, span, sign);
}

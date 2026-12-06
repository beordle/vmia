#include "shared_cache.h"
#include "abi/darwin/cache.h"
#include "darwin_guest.h"
#include "core/errno_map.h"

#include <errno.h>
#include <mach/vm_prot.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    CacheMapping mapping;
    int fd;
} CacheSegment;

static int compare_segments(const void *left, const void *right) {
    uint64_t a = ((const CacheSegment *)left)->mapping.address;
    uint64_t b = ((const CacheSegment *)right)->mapping.address;
    return (a > b) - (a < b);
}

static int read_segments(const GuestMemory *memory, const uint64_t args[6], CacheSegment *segments) {
    const uint64_t mask = memory->page_size - 1;
    size_t index = 0;
    for (size_t i = 0; i < args[0]; ++i) {
        CacheFile file;
        if (guest_copy_in(memory, args[1] + i * sizeof(file), &file, sizeof(file))) return -LINUX_EFAULT;
        if (!file.mapping_count || file.mapping_count > args[2] - index) return -LINUX_EINVAL;
        int fd = -1;
        struct stat st = {0};
        if (file.fd != -1) {
            fd = darwin_guest_file(file.fd);
            if (fd < 0) return -LINUX_EBADF;
            if (fstat(fd, &st)) return -darwin_linux_errno(errno);
            unsigned char magic[16];
            if (!S_ISREG(st.st_mode) || pread(fd, magic, sizeof(magic), 0) != sizeof(magic) ||
                memcmp(magic, "dyld_v1  arm64e", 15)) return -LINUX_ENOEXEC;
        }
        for (uint32_t j = 0; j < file.mapping_count; ++j, ++index) {
            CacheMapping *map = &segments[index].mapping;
            if (guest_copy_in(memory, args[3] + index * sizeof(*map), map, sizeof(*map))) return -LINUX_EFAULT;
            if (!map->size || ((map->address | map->size) & mask) ||
                !guest_user_range((GuestAddress){map->address}, map->size))
                return -LINUX_EINVAL;
            if (fd >= 0 && ((map->file_offset & mask) || map->file_offset > (uint64_t)st.st_size ||
                           map->size > (uint64_t)st.st_size - map->file_offset))
                return -LINUX_EINVAL;
            if (fd < 0 && (map->slide_size || (map->init_prot & VM_PROT_EXECUTE))) return -LINUX_EINVAL;
            segments[index].fd = fd;
        }
    }
    if (index != args[2]) return -LINUX_EINVAL;
    qsort(segments, index, sizeof(*segments), compare_segments);
    for (size_t i = 1; i < index; ++i) {
        CacheMapping *prev = &segments[i - 1].mapping;
        if (segments[i].mapping.address < prev->address + prev->size) return -LINUX_EINVAL;
    }
    return segments[0].fd < 0 ? -LINUX_EINVAL : 0;
}

static uint64_t sign_cache_pointer(uint64_t target, uint64_t modifier, int data_key) {
    if (data_key)
        __asm__ volatile(".arch armv8.3-a\n\tpacda %0, %1" : "+r"(target) : "r"(modifier));
    else
        __asm__ volatile(".arch armv8.3-a\n\tpacia %0, %1" : "+r"(target) : "r"(modifier));
    return target;
}

static unsigned guest_permissions(uint32_t prot) {
    return (prot & VM_PROT_READ ? GUEST_READ : 0) |
           (prot & VM_PROT_WRITE ? GUEST_WRITE : 0) |
           (prot & VM_PROT_EXECUTE ? GUEST_EXEC : 0);
}

static int host_permissions(uint32_t prot) {
    return (prot & (VM_PROT_READ | VM_PROT_EXECUTE) ? PROT_READ : 0) |
           (prot & VM_PROT_WRITE ? PROT_WRITE : 0);
}

static int map_segments(const GuestMemory *memory, const CacheSegment *segments, size_t count,
                        unsigned char *region, uint64_t first, uint64_t span) {
    for (size_t i = 0; i < count; ++i) {
        const CacheMapping *map = &segments[i].mapping;
        int prot = host_permissions(map->init_prot) | ((map->slide_size || segments[i].fd < 0) ? PROT_WRITE : 0);
        int flags = MAP_FIXED | MAP_PRIVATE | (segments[i].fd < 0 ? MAP_ANON : 0);
        unsigned char *target = region + (map->address - first);
        off_t offset = segments[i].fd < 0 ? 0 : (off_t)map->file_offset;
        if (mmap(target, map->size, prot, flags, segments[i].fd, offset) == MAP_FAILED)
            return -darwin_linux_errno(errno);
        if (segments[i].fd < 0 && guest_copy_in(memory, map->file_offset, target, map->size))
            return -LINUX_EFAULT;
    }
    for (size_t i = 0; i < count; ++i) {
        const CacheMapping *map = &segments[i].mapping;
        unsigned char *target = region + (map->address - first);
        if (map->slide_size) {
            int info_mapped = 0;
            for (size_t j = 0; j < count; ++j) {
                const CacheMapping *file = &segments[j].mapping;
                if (segments[j].fd >= 0 && (file->init_prot & VM_PROT_READ) &&
                    map->slide_address >= file->address && map->slide_size <= file->size &&
                    map->slide_address - file->address <= file->size - map->slide_size) {
                    info_mapped = 1;
                    break;
                }
            }
            if (!info_mapped) return -LINUX_ENOEXEC;
            const unsigned char *info = region + (map->slide_address - first);
            int error = darwin_cache_rebase_v5(target, map->size, info, map->slide_size,
                                               first, (uintptr_t)region, span, sign_cache_pointer);
            if (error) return error;
        }
        if ((map->slide_size || segments[i].fd < 0) &&
            mprotect(target, map->size, host_permissions(map->init_prot)))
            return -darwin_linux_errno(errno);
    }
    return 0;
}

int darwin_shared_cache_map(GuestMemory *memory, const uint64_t args[6], uint64_t *base) {
    if (*base) return -LINUX_EEXIST;
    if (!args[0] || args[0] > 64 || args[2] < args[0] || args[2] > 512 ||
        !guest_user_range((GuestAddress){args[1]}, args[0] * sizeof(CacheFile)) ||
        !guest_user_range((GuestAddress){args[3]}, args[2] * sizeof(CacheMapping)))
        return -LINUX_EINVAL;
    size_t count = (size_t)args[2];
    CacheSegment *segments = calloc(count, sizeof(*segments));
    if (!segments) return -LINUX_ENOMEM;
    int error = read_segments(memory, args, segments);
    unsigned char *mapping = MAP_FAILED;
    uint64_t first = 0, span = 0;
    GuestRegion *regions = NULL;
    if (!error) {
        first = segments[0].mapping.address;
        const CacheMapping *last = &segments[count - 1].mapping;
        span = last->address - first + last->size;
        size_t max_count = SIZE_MAX / sizeof(GuestRegion);
        if (memory->region_count > max_count - count * 2) error = -LINUX_ENOMEM;
        else {
            regions = malloc((memory->region_count + count * 2) * sizeof(*regions));
            if (!regions) error = -LINUX_ENOMEM;
        }
    }
    if (!error) {
        // Keep the guest cache separate from the worker's own library mappings. The guest dyld
        // learns the resulting slide through shared_region_check_np.
        mapping = mmap((void *)UINT64_C(0x3000000000), span, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (mapping == MAP_FAILED) error = -darwin_linux_errno(errno);
        else error = map_segments(memory, segments, count, mapping, first, span);
    }
    if (error) {
        if (mapping != MAP_FAILED) munmap(mapping, span);
        free(regions);
    } else {
        size_t used = memory->region_count;
        if (used) memcpy(regions, memory->regions, used * sizeof(*regions));
        uint64_t next = first;
        for (size_t i = 0; i < count; ++i) {
            const CacheMapping *map = &segments[i].mapping;
            if (map->address > next)
                regions[used++] = (GuestRegion){.start = {(uintptr_t)mapping + next - first},
                                               .size = map->address - next};
            regions[used++] = (GuestRegion){.start = {(uintptr_t)mapping + map->address - first},
                                           .size = map->size, .permissions = guest_permissions(map->init_prot)};
            next = map->address + map->size;
        }
        free(memory->regions);
        memory->regions = regions;
        memory->region_count = used;
        *base = (uintptr_t)mapping;
    }
    free(segments);
    return error;
}

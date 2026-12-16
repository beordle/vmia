#include "shared_cache.h"
#include "abi/darwin/cache.h"
#include "darwin_guest.h"
#include "darwin_vm.h"
#include "window_memory.h"
#include "host/posix/errno_map.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/vm_prot.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    CacheMapping mapping;
    int fd;
    dev_t device;
    ino_t inode;
} CacheSegment;

typedef struct {
    int enforcing;
    unsigned files, protected_files, immutable_files;
    int has_text;
} CacheProvenance;

static int host_protects_system_files(void) {
    enum { ALLOW_UNRESTRICTED_FS = 1u << 1, ALLOW_UNAUTHENTICATED_ROOT = 1u << 11 };
    int (*configuration)(uint32_t *) = dlsym(RTLD_DEFAULT, "csr_get_active_config");
    uint32_t flags = UINT32_MAX;
    return configuration && !configuration(&flags) &&
           !(flags & (ALLOW_UNRESTRICTED_FS | ALLOW_UNAUTHENTICATED_ROOT));
}

static int protected_cache_file(int fd, const struct stat *status,
                                const DarwinCacheFileHeader *header) {
    // SIP protects the backing inode. The signature registration reports the signed extent.
    if (status->st_uid || !(status->st_flags & SF_RESTRICTED)) return 0;
    fsignatures_t signature = {.fs_file_start = 0,
                               .fs_blob_start = (void *)(uintptr_t)header->signature_offset,
                               .fs_blob_size = (size_t)header->signature_size};
    return fcntl(fd, F_ADDFILESIGS_RETURN, &signature) == 0 &&
           signature.fs_file_start > 0 && (uint64_t)signature.fs_file_start >= header->signature_offset;
}

static int read_cache_header(int fd, const struct stat *status, DarwinCacheFileHeader *header) {
    if (!S_ISREG(status->st_mode) || pread(fd, header, sizeof(*header), 0) != sizeof(*header) ||
        (memcmp(header->magic, "dyld_v1  arm64e", 15) &&
         memcmp(header->magic, "dyld_v1   arm64", 15))) return 0;
    uint64_t file_size = (uint64_t)status->st_size;
    return header->mapping_count && header->mapping_count <= DARWIN_CACHE_MAX_MAPPINGS &&
           header->mapping_offset >= sizeof(*header) && header->mapping_offset <= header->signature_offset &&
           header->mapping_count * sizeof(DarwinCacheFileMapping) <=
               header->signature_offset - header->mapping_offset &&
           header->signature_offset <= file_size && header->signature_size &&
           header->signature_size <= file_size - header->signature_offset;
}

int darwin_shared_cache_platform_header(int fd, uint64_t length) {
    struct stat status;
    DarwinCacheFileHeader header;
    DarwinCacheFileMapping first;
    if (fd < 0 || fstat(fd, &status) || !read_cache_header(fd, &status, &header) ||
        !host_protects_system_files() || !protected_cache_file(fd, &status, &header) ||
        pread(fd, &first, sizeof(first), header.mapping_offset) != sizeof(first)) return 0;
    CacheMapping probe = {.address = first.address, .size = length, .file_offset = 0,
                          .max_prot = VM_PROT_READ | VM_PROT_EXECUTE, .init_prot = VM_PROT_READ | VM_PROT_EXECUTE};
    return darwin_cache_text_mapping(&probe, &first, 1, header.signature_offset);
}

static int compare_segments(const void *left, const void *right) {
    uint64_t a = ((const CacheSegment *)left)->mapping.address;
    uint64_t b = ((const CacheSegment *)right)->mapping.address;
    return (a > b) - (a < b);
}

static int read_segments(const GuestMemory *memory, const CacheFile *files, size_t file_count,
                          uint64_t mappings, size_t mapping_count, CacheSegment *segments,
                          CacheProvenance *provenance) {
    DarwinCacheFileMapping layout[DARWIN_CACHE_MAX_MAPPINGS];
    const uint64_t mask = memory->page_size - 1;
    size_t index = 0;
    for (size_t i = 0; i < file_count; ++i) {
        const CacheFile *file = &files[i];
        if (!file->mapping_count || file->mapping_count > mapping_count - index) return -LINUX_EINVAL;
        int fd = -1;
        struct stat st = {0};
        DarwinCacheFileHeader header = {0};
        if (file->fd != -1) {
            fd = darwin_guest_file(file->fd);
            if (fd < 0) return -LINUX_EBADF;
            if (fstat(fd, &st)) return -darwin_linux_errno(errno);
            if (!read_cache_header(fd, &st, &header)) return -LINUX_ENOEXEC;
            size_t table_size = header.mapping_count * sizeof(*layout);
            if (pread(fd, layout, table_size, header.mapping_offset) != (ssize_t)table_size) return -LINUX_ENOEXEC;
            ++provenance->files;
            if (provenance->enforcing && protected_cache_file(fd, &st, &header)) {
                ++provenance->immutable_files;
                if (darwin_guest_lower_file(file->fd)) ++provenance->protected_files;
            }
        }
        for (uint32_t j = 0; j < file->mapping_count; ++j, ++index) {
            CacheMapping *map = &segments[index].mapping;
            if (guest_copy_in(memory, mappings + index * sizeof(*map), map, sizeof(*map))) return -LINUX_EFAULT;
            if (!map->size || ((map->address | map->size) & mask) ||
                !guest_user_range((GuestAddress){map->address}, map->size))
                return -LINUX_EINVAL;
            if (fd >= 0 && ((map->file_offset & mask) || map->file_offset > (uint64_t)st.st_size ||
                           map->size > (uint64_t)st.st_size - map->file_offset))
                return -LINUX_EINVAL;
            if (fd < 0 && (map->slide_size || (map->init_prot & VM_PROT_EXECUTE))) return -LINUX_EINVAL;
            if (map->init_prot & VM_PROT_EXECUTE) {
                if (!darwin_cache_text_mapping(map, layout, header.mapping_count, header.signature_offset))
                    return -LINUX_ENOEXEC;
                provenance->has_text = 1;
            }
            segments[index].fd = fd;
            segments[index].device = st.st_dev;
            segments[index].inode = st.st_ino;
        }
    }
    if (index != mapping_count) return -LINUX_EINVAL;
    qsort(segments, index, sizeof(*segments), compare_segments);
    for (size_t i = 1; i < index; ++i) {
        CacheMapping *prev = &segments[i - 1].mapping;
        if (segments[i].mapping.address < prev->address + prev->size) return -LINUX_EINVAL;
    }
    return segments[0].fd < 0 ? -LINUX_EINVAL : 0;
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

// Save only the privately rebased segments, before the first guest can
// modify them. All other segments are mapped afresh, including the dynamic
// configuration block whose source is a guest pointer rather than a file.
typedef struct {
    CacheMapping mapping;
    dev_t device;
    ino_t inode;
    int anonymous;
    void *pages;
} CacheImage;

typedef struct DarwinCacheSeed {
    uintptr_t base;
    size_t count;
    CacheImage images[];
} DarwinCacheSeed;

static int seed_matches(const DarwinCacheSeed *seed, const CacheSegment *segments, size_t count, uintptr_t base) {
    if (!seed || seed->base != base || seed->count != count) return 0;
    for (size_t i = 0; i < count; ++i) {
        const CacheImage *image = &seed->images[i];
        CacheMapping key = segments[i].mapping;
        if (segments[i].fd < 0) key.file_offset = 0;
        if (image->anonymous != (segments[i].fd < 0) || image->device != segments[i].device || image->inode != segments[i].inode ||
            memcmp(&image->mapping, &key, sizeof(key))) return 0;
    }
    return 1;
}

static DarwinCacheSeed *save_seed(const CacheSegment *segments, size_t count, uintptr_t base, uint64_t first) {
    // One bounded snapshot per worker family. A failed allocation only
    // leaves that segment to be rebased by each process.
    uint64_t budget = UINT64_C(512) << 20;
    if (count > DARWIN_CACHE_MAX_MAPPINGS) return NULL;
    DarwinCacheSeed *seed = calloc(1, sizeof(*seed) + count * sizeof(CacheImage));
    if (!seed) return NULL;
    seed->base = base;
    seed->count = count;
    for (size_t i = 0; i < count; ++i) {
        const CacheSegment *seg = &segments[i];
        CacheImage *image = &seed->images[i];
        image->mapping = seg->mapping;
        image->device = seg->device;
        image->inode = seg->inode;
        image->anonymous = seg->fd < 0;
        if (image->anonymous) image->mapping.file_offset = 0;
        size_t size = seg->mapping.size;
        if (!seg->mapping.slide_size || size > budget || !(seg->mapping.init_prot & VM_PROT_READ)) continue;
        void *copy = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (copy == MAP_FAILED) continue;
        uintptr_t source = base + (seg->mapping.address - first);
        if (mach_vm_copy(mach_task_self(), source, size, (uintptr_t)copy) != KERN_SUCCESS ||
            mprotect(copy, size, PROT_READ)) {
            munmap(copy, size);
            continue;
        }
        image->pages = copy;
        budget -= size;
    }
    return seed;
}

typedef struct {
    unsigned char *target;
    size_t size;
    const unsigned char *info;
    size_t info_size;
    uint32_t page_begin;
    uint32_t page_end;
} RebaseSlice;

typedef struct {
    const RebaseSlice *slices;
    size_t count;
    uint64_t first;
    uintptr_t mapped;
    uint64_t span;
    atomic_size_t next;
    atomic_int error;
} RebasePool;

static void *rebase_pool_worker(void *arg) {
    RebasePool *pool = arg;
    for (;;) {
        if (atomic_load_explicit(&pool->error, memory_order_relaxed)) break;
        size_t idx = atomic_fetch_add_explicit(&pool->next, 1, memory_order_relaxed);
        if (idx >= pool->count) break;
        const RebaseSlice *s = &pool->slices[idx];
        int err = darwin_cache_rebase_v5_range(s->target, s->size, s->info, s->info_size,
                                               pool->first, pool->mapped, pool->span,
                                               s->page_begin, s->page_end, NULL);
        if (err) {
            int expected = 0;
            atomic_compare_exchange_strong(&pool->error, &expected, err);
            break;
        }
    }
    return NULL;
}

static int rebase_slices_parallel(const RebaseSlice *slices, size_t count,
                                  uint64_t first, uintptr_t mapped, uint64_t span) {
    if (!count) return 0;
    if (count == 1) {
        const RebaseSlice *s = &slices[0];
        return darwin_cache_rebase_v5_range(s->target, s->size, s->info, s->info_size,
                                            first, mapped, span, s->page_begin, s->page_end, NULL);
    }
    RebasePool pool = {
        .slices = slices, .count = count, .first = first, .mapped = mapped, .span = span,
        .next = 0, .error = 0,
    };
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    size_t helpers = ncpu > 1 ? (size_t)(ncpu - 1) : 0;
    if (helpers > 7) helpers = 7;
    if (helpers >= count) helpers = count - 1;
    pthread_t threads[7];
    size_t started = 0;
    for (size_t i = 0; i < helpers; ++i) {
        if (pthread_create(&threads[started], NULL, rebase_pool_worker, &pool) == 0) ++started;
    }
    rebase_pool_worker(&pool);
    for (size_t i = 0; i < started; ++i) (void)pthread_join(threads[i], NULL);
    return atomic_load_explicit(&pool.error, memory_order_relaxed);
}

static int push_rebase_slices(RebaseSlice **slices, size_t *count, size_t *cap,
                              unsigned char *target, size_t size, const unsigned char *info, size_t info_size,
                              uint64_t first, uint64_t span) {
    uint32_t pages = 0;
    int err = darwin_cache_v5_page_count(size, info, info_size, first, span, &pages);
    if (err) return err;
    enum { SLICE_PAGES = 64 };
    for (uint32_t p = 0; p < pages; p += SLICE_PAGES) {
        uint32_t end = p + SLICE_PAGES < pages ? p + SLICE_PAGES : pages;
        if (*count == *cap) {
            size_t next_cap = *cap ? *cap * 2 : 64;
            RebaseSlice *grown = realloc(*slices, next_cap * sizeof(*grown));
            if (!grown) return -LINUX_ENOMEM;
            *slices = grown;
            *cap = next_cap;
        }
        (*slices)[(*count)++] = (RebaseSlice){
            .target = target, .size = size, .info = info, .info_size = info_size,
            .page_begin = p, .page_end = end,
        };
    }
    return 0;
}

static int map_segments(const GuestMemory *memory, const CacheSegment *segments, size_t count,
                        unsigned char *region, uint64_t first, uint64_t span, const DarwinCacheSeed *seed) {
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
    RebaseSlice *slices = NULL;
    size_t slice_count = 0, slice_cap = 0;
    int error = 0;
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
            if (!info_mapped) { error = -LINUX_ENOEXEC; break; }
            const void *pages = seed ? seed->images[i].pages : NULL;
            if (pages) {
                if (mach_vm_copy(mach_task_self(), (uintptr_t)pages, map->size, (uintptr_t)target) != KERN_SUCCESS) {
                    error = -LINUX_EIO;
                    break;
                }
            } else {
                const unsigned char *info = region + (map->slide_address - first);
                error = push_rebase_slices(&slices, &slice_count, &slice_cap,
                                           target, map->size, info, map->slide_size, first, span);
                if (error) break;
            }
        }
    }
    if (!error && slice_count)
        error = rebase_slices_parallel(slices, slice_count, first, (uintptr_t)region, span);
    free(slices);
    if (error) return error;
    for (size_t i = 0; i < count; ++i) {
        const CacheMapping *map = &segments[i].mapping;
        unsigned char *target = region + (map->address - first);
        if ((map->slide_size || segments[i].fd < 0) &&
            mprotect(target, map->size, host_permissions(map->init_prot)))
            return -darwin_linux_errno(errno);
    }
    return 0;
}

static int copy_guest_to_window(const GuestMemory *memory, DarwinGuestSpace *space, uint64_t src_guest,
                                uint64_t dst_guest, uint64_t size) {
    unsigned char buf[16384];
    uint64_t off = 0;
    while (off < size) {
        uint64_t chunk = size - off < sizeof(buf) ? size - off : (uint64_t)sizeof(buf);
        if (guest_copy_in(memory, src_guest + off, buf, (size_t)chunk)) return -LINUX_EFAULT;
        void *dst = darwin_space_at(space, dst_guest + off);
        if (!dst) return -LINUX_EFAULT;
        uint64_t piece = guest_window_piece(&space->window.view, dst_guest + off, chunk);
        if (piece < chunk) chunk = piece;
        if (!chunk) return -LINUX_EFAULT;
        memcpy(dst, buf, (size_t)chunk);
        off += chunk;
    }
    return 0;
}

static int map_segments_window(DarwinGuestSpace *space, const GuestMemory *memory, const CacheSegment *segments,
                               size_t count, uint64_t guest_base, uint64_t first, uint64_t span) {
    for (size_t i = 0; i < count; ++i) {
        const CacheMapping *map = &segments[i].mapping;
        int prot = host_permissions(map->init_prot) | ((map->slide_size || segments[i].fd < 0) ? PROT_WRITE : 0);
        int flags = MAP_FIXED | MAP_PRIVATE | (segments[i].fd < 0 ? MAP_ANON : 0);
        uint64_t seg_guest = guest_base + (map->address - first);
        off_t offset = segments[i].fd < 0 ? 0 : (off_t)map->file_offset;
        if (darwin_space_map(space, (void *)(uintptr_t)seg_guest, map->size, prot, flags,
                             segments[i].fd, offset) == MAP_FAILED)
            return -darwin_linux_errno(errno);
        if (segments[i].fd < 0) {
            int err = copy_guest_to_window(memory, space, map->file_offset, seg_guest, map->size);
            if (err) return err;
        }
    }
    MmSpace mm = darwin_space_mm(space);
    RebaseSlice *slices = NULL;
    size_t slice_count = 0, slice_cap = 0;
    int error = 0;
    for (size_t i = 0; i < count; ++i) {
        const CacheMapping *map = &segments[i].mapping;
        uint64_t seg_guest = guest_base + (map->address - first);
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
            if (!info_mapped) { error = -LINUX_ENOEXEC; break; }
            uint64_t info_guest = guest_base + (map->slide_address - first);
            if (guest_window_piece(&space->window.view, seg_guest, map->size) < map->size ||
                guest_window_piece(&space->window.view, info_guest, map->slide_size) < map->slide_size) {
                error = -LINUX_ENOMEM;
                break;
            }
            unsigned char *target = (unsigned char *)darwin_space_at(space, seg_guest);
            const unsigned char *info = (const unsigned char *)darwin_space_at(space, info_guest);
            error = push_rebase_slices(&slices, &slice_count, &slice_cap,
                                       target, map->size, info, map->slide_size, first, span);
            if (error) break;
        }
    }
    if (!error && slice_count)
        error = rebase_slices_parallel(slices, slice_count, first, (uintptr_t)guest_base, span);
    free(slices);
    if (error) return error;
    for (size_t i = 0; i < count; ++i) {
        const CacheMapping *map = &segments[i].mapping;
        uint64_t seg_guest = guest_base + (map->address - first);
        if ((map->slide_size || segments[i].fd < 0)) {
            int err = mm.host->protect(&mm, seg_guest, map->size, guest_permissions(map->init_prot));
            if (err) return err;
        }
    }
    return 0;
}

int darwin_shared_cache_map(GuestMemory *memory, const CacheFile *files, size_t file_count,
                            uint64_t mappings, size_t count, uint64_t *base, int *protected_code) {
    CacheSegment *segments = calloc(count, sizeof(*segments));
    if (!segments) return -LINUX_ENOMEM;
    int trace = darwin_guest_trace_fd();
    DarwinCacheSeed **slot = memory->window ? NULL : darwin_guest_cache_seed(memory);
    CacheProvenance provenance = {.enforcing = (slot || protected_code || trace >= 0) && host_protects_system_files()};
    int error = read_segments(memory, files, file_count, mappings, count, segments, &provenance);
    unsigned char *mapping = MAP_FAILED;
    uint64_t guest_base = 0;
    uint64_t first = 0, span = 0;
    GuestRegion *regions = NULL;
    DarwinGuestSpace *window_space = memory->window ? (DarwinGuestSpace *)memory : NULL;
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
        if (window_space) {
            // Deterministic 4 GiB-aligned guest VA inside the unified 47-bit GuestWindow
            // (well above xzone_malloc 16..63 GiB and below MM_ARENA/stack).
            guest_base = UINT64_C(0x3000000000);
            error = map_segments_window(window_space, memory, segments, count, guest_base, first, span);
        } else {
            // Keep the guest cache separate from the worker's own library mappings. The guest dyld
            // learns the resulting slide through shared_region_check_np.
            // Pointer authentication depends on the actual address. An ordinary
            // mmap hint may miss, in which case rebase the original files.
            if (!provenance.has_text || provenance.immutable_files != provenance.files) slot = NULL;
            const DarwinCacheSeed *seed = slot ? *slot : NULL;
            // Leave room for exec-time allocations below a reusable mapping.
            uintptr_t hint = slot ? UINT64_C(0x7800000000) : UINT64_C(0x3000000000);
            if (seed) hint = seed->base;
            mapping = mmap((void *)hint, span, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
            if (mapping == MAP_FAILED) error = -darwin_linux_errno(errno);
            else {
                guest_base = (uintptr_t)mapping;
                if (!seed_matches(seed, segments, count, guest_base)) seed = NULL;
                error = map_segments(memory, segments, count, mapping, first, span, seed);
                // A failed copy may have changed part of the destination.
                // Start over from clean file mappings before applying fixups.
                if (error && seed) error = map_segments(memory, segments, count, mapping, first, span, NULL);
                if (!error && slot && !*slot) *slot = save_seed(segments, count, guest_base, first);
            }
        }
    }
    if (error) {
        if (window_space && guest_base) darwin_space_unmap(window_space, (void *)(uintptr_t)guest_base, span);
        else if (mapping != MAP_FAILED) munmap(mapping, span);
        free(regions);
    } else {
        size_t used = memory->region_count;
        if (used) guest_regions_copy(memory, regions);
        uint64_t next = first;
        for (size_t i = 0; i < count; ++i) {
            const CacheMapping *map = &segments[i].mapping;
            if (map->address > next)
                regions[used++] = (GuestRegion){.start = {guest_base + next - first},
                                               .size = map->address - next};
            regions[used++] = (GuestRegion){.start = {guest_base + map->address - first},
                                           .size = map->size, .permissions = guest_permissions(map->init_prot)};
            next = map->address + map->size;
        }
        guest_regions_dispose(memory);
        memory->regions = regions;
        memory->region_count = used;
        // Keep flat region table strictly sorted so O(log N) binary search stays active.
        for (size_t i = 1; i < used; ++i) {
            GuestRegion key = regions[i];
            size_t j = i;
            while (j > 0 && regions[j - 1].start.value > key.start.value) {
                regions[j] = regions[j - 1];
                --j;
            }
            regions[j] = key;
        }
        int ordered = 1;
        for (size_t i = 0; i < used; ++i) {
            if (!regions[i].size || (i && regions[i - 1].start.value + regions[i - 1].size > regions[i].start.value)) {
                ordered = 0;
                break;
            }
        }
        memory->regions_indexed = ordered;
        KernelProcess *proc = darwin_guest_process();
        if (proc) proc->darwin.cache_backing_count = 0;
        for (size_t i = 0; i < count; ++i) {
            const CacheMapping *map = &segments[i].mapping;
            unsigned perms = guest_permissions(map->init_prot);
            if ((perms & (GUEST_EXEC | GUEST_WRITE)) == GUEST_EXEC && segments[i].fd >= 0)
                darwin_guest_notify_mapped_file(memory, guest_base + map->address - first, map->size,
                                                map->file_offset, segments[i].fd);
            if (proc && (perms & GUEST_READ) && segments[i].fd >= 0 &&
                proc->darwin.cache_backing_count < DARWIN_CACHE_BACKINGS_MAX) {
                char fpath[1024] = "";
                if (fcntl(segments[i].fd, F_GETPATH, fpath) == 0 && fpath[0] == '/' && strlen(fpath) < 256) {
                    DarwinCacheBacking *b = &proc->darwin.cache_backings[proc->darwin.cache_backing_count];
                    memset(b, 0, sizeof(*b));
                    b->guest_start = guest_base + map->address - first;
                    b->size = map->size;
                    b->file_offset = map->file_offset;
                    b->writable = (perms & GUEST_WRITE) ? 1u : 0u;
                    snprintf(b->path, sizeof(b->path), "%s", fpath);
                    int ok = 1;
                    if (map->slide_size) {
                        ok = 0;
                        for (size_t j = 0; j < count; ++j) {
                            const CacheMapping *file = &segments[j].mapping;
                            if (segments[j].fd >= 0 && (file->init_prot & VM_PROT_READ) &&
                                map->slide_address >= file->address && map->slide_size <= file->size &&
                                map->slide_address - file->address <= file->size - map->slide_size) {
                                char spath[1024] = "";
                                if (fcntl(segments[j].fd, F_GETPATH, spath) == 0 && spath[0] == '/' &&
                                    strlen(spath) < 256) {
                                    b->slide_info_offset = file->file_offset + (map->slide_address - file->address);
                                    b->slide_info_size = map->slide_size;
                                    b->cache_first = first;
                                    b->cache_guest_base = guest_base;
                                    b->cache_span = span;
                                    snprintf(b->slide_info_path, sizeof(b->slide_info_path), "%s", spath);
                                    ok = 1;
                                }
                                break;
                            }
                        }
                    }
                    if (ok) proc->darwin.cache_backing_count++;
                }
            }
        }
        *base = guest_base;
        if (protected_code)
            *protected_code = provenance.has_text && provenance.files == provenance.protected_files;
        if (trace >= 0)
            dprintf(trace, "elfrun Darwin shared cache protected files=%u/%u worker=%d\n",
                    provenance.protected_files, provenance.files, getpid());
    }
    free(segments);
    return error;
}

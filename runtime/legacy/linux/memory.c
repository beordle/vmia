#define _GNU_SOURCE
#include "memory.h"
#include "../core/mm.h"

#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>

static uint64_t align_down(const LinuxMemory *memory, uint64_t addr) {
    return addr & ~(uint64_t)(memory->guest.page_size - 1);
}

static uint64_t align_up(const LinuxMemory *memory, uint64_t addr) {
    return align_down(memory, addr + memory->guest.page_size - 1);
}

uintptr_t linux_memory_reserve(void) {
    size_t span = 2 * LINUX_GUEST_ARENA_SIZE;
    void *mapping = mmap(NULL, span, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (mapping == MAP_FAILED) return 0;
    uintptr_t start = (uintptr_t)mapping;
    uintptr_t base = (start + LINUX_GUEST_ARENA_SIZE - 1) & ~(LINUX_GUEST_ARENA_SIZE - 1);
    if (base > start) munmap((void *)start, base - start);
    uintptr_t end = base + LINUX_GUEST_ARENA_SIZE;
    if (end < start + span) munmap((void *)end, start + span - end);
    return base;
}

int linux_memory_reserve_at(uintptr_t base) {
    void *mapping = mmap((void *)base, LINUX_GUEST_ARENA_SIZE, PROT_NONE,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (mapping == MAP_FAILED) return -errno;
    if ((uintptr_t)mapping == base) return 0;
    munmap(mapping, LINUX_GUEST_ARENA_SIZE);
    return -EEXIST;
}

void linux_memory_init(LinuxMemory *memory, uintptr_t base, size_t page) {
    *memory = (LinuxMemory){.guest.page_size = page, .base = base, .brk = base + page};
}

void linux_memory_reset(LinuxMemory *memory) {
    if (!memory->base) return;
    if (mmap((void *)memory->base, LINUX_GUEST_IMAGE_SIZE, PROT_NONE,
             MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0) == MAP_FAILED)
        abort();
    mm_clear_regions(&memory->guest);
    guest_pager_destroy(&memory->pager);
    linux_memory_init(memory, memory->base, memory->guest.page_size);
}

static int inside(const LinuxMemory *memory, uint64_t addr, uint64_t size) {
    return addr >= memory->base + memory->guest.page_size && addr < memory->base + LINUX_GUEST_IMAGE_SIZE &&
           size <= memory->base + LINUX_GUEST_IMAGE_SIZE - addr;
}

static uint64_t find_space(const LinuxMemory *memory, uint64_t size) {
    uint64_t addr = memory->base + LINUX_GUEST_HEAP_SIZE;
    for (size_t i = 0; i < memory->guest.region_count; ++i) {
        GuestRegion r = memory->guest.regions[i];
        if (r.start.value >= addr && r.start.value - addr >= size) break;
        if (r.start.value + r.size > addr) addr = r.start.value + r.size;
    }
    return inside(memory, addr, size) ? addr : 0;
}

static int valid_size(const LinuxMemory *memory, uint64_t size) {
    return size && size <= LINUX_GUEST_IMAGE_SIZE - memory->guest.page_size;
}

int64_t linux_memory_map(LinuxMemory *memory, const uint64_t args[6], int host_fd,
                         const unsigned char *bytes, size_t file_size, uint64_t archive_inode) {
    uint64_t addr = args[0], size = args[1], prot = args[2], flags = args[3], offset = args[5];
    int error = mm_prepare_map(&memory->guest, prot, offset, &size);
    if (error) return error;
    if (!valid_size(memory, size)) return -EINVAL;
    uint64_t type = flags & MAP_TYPE;
    if (type != MAP_PRIVATE && type != MAP_SHARED) return -EINVAL;
    if (flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)) {
        if (addr != align_down(memory, addr) || !inside(memory, addr, size)) return -EINVAL;
        if ((flags & MAP_FIXED_NOREPLACE) && !mm_range_free(&memory->guest, addr, size)) return -EEXIST;
    } else {
        addr = align_down(memory, addr);
        if (addr < memory->base + LINUX_GUEST_HEAP_SIZE || !inside(memory, addr, size) ||
            !mm_range_free(&memory->guest, addr, size)) addr = find_space(memory, size);
        if (!addr) return -ENOMEM;
    }
    if (bytes && type == MAP_SHARED && (prot & PROT_WRITE)) return -EACCES;
    GuestRegion region = {.start = {addr}, .size = size, .permissions = mm_perms_from_linux_prot(prot),
                          .flags = type == MAP_SHARED ? GUEST_MAP_SHARED : 0};
    if (bytes || host_fd >= 0) {
        region.flags |= GUEST_MAP_FILE;
        region.offset = offset;
        if (host_fd >= 0) {
            struct stat statbuf;
            if (fstat(host_fd, &statbuf)) return -errno;
            region.backing = (GuestBacking){statbuf.st_dev, statbuf.st_ino};
        } else {
            region.backing = (GuestBacking){GUEST_BACKING_ARCHIVE_DEVICE, archive_inode};
        }
    } else {
        region.flags |= GUEST_MAP_ANONYMOUS;
    }
    error = mm_reserve_regions(&memory->guest, 2);
    if (error) return error;
    int native_flags = (int)type | MAP_FIXED;
    if (host_fd < 0) native_flags |= MAP_ANONYMOUS;
    if (bytes) {
        // Tar file offsets need not be page aligned. Stage just the requested mapping.
        void *copy = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (copy == MAP_FAILED) return -errno;
        if (offset < file_size) {
            size_t count = file_size - offset;
            memcpy(copy, bytes + offset, count < size ? count : size);
        }
        if (mprotect(copy, size, (int)prot) ||
            mremap(copy, size, size, MREMAP_MAYMOVE | MREMAP_FIXED, (void *)addr) == MAP_FAILED) {
            error = -errno;
            munmap(copy, size);
            return error;
        }
    } else if (mmap((void *)addr, size, (int)prot, native_flags, host_fd,
                    host_fd < 0 ? 0 : (off_t)offset) == MAP_FAILED) {
        return -errno;
    }
    mm_replace_region(&memory->guest, region);
    guest_pager_forget(&memory->pager, addr, size);
    return (int64_t)addr;
}

static int publish_snapshot(uint64_t start, size_t length, unsigned permissions) {
    return mprotect((void *)(uintptr_t)start, length, mm_linux_prot_from_perms(permissions)) ? -errno : 0;
}

static int prepare_snapshot_access(const GuestMemory *guest, uint64_t start, size_t size) {
    // GuestMemory is the first member and the process lock is held by the caller.
    LinuxMemory *memory = (LinuxMemory *)guest;
    return guest_pager_prepare(&memory->pager, start, size);
}

int linux_memory_enable_pager(LinuxMemory *memory) {
    int error = guest_pager_init(&memory->pager, memory->base, LINUX_GUEST_IMAGE_SIZE,
                                 memory->guest.page_size, publish_snapshot);
    if (!error) memory->guest.prepare_access = prepare_snapshot_access;
    return error;
}

int linux_memory_map_snapshot(LinuxMemory *memory, GuestRegion region, int fd, uint64_t offset) {
    uint64_t addr = region.start.value;
    if (!inside(memory, addr, region.size) || !mm_range_free(&memory->guest, addr, region.size)) return -EINVAL;
    int error = mm_reserve_regions(&memory->guest, 1);
    if (error) return error;
    void *address = (void *)(uintptr_t)addr;
    bool pending = memory->pager.pages && region.permissions;
    int prot = pending ? PROT_NONE : (int)mm_linux_prot_from_perms(region.permissions);
    if (mmap(address, region.size, prot, MAP_PRIVATE | MAP_FIXED, fd, (off_t)offset) == MAP_FAILED) return -errno;
    if (madvise(address, region.size, MADV_RANDOM)) return -errno;
    if (pending && (error = guest_pager_track(&memory->pager, addr, region.size, region.permissions))) return error;
    // The snapshot supplies the initial bytes. To the guest this remains a
    // private anonymous mapping, including after a split or a replacement.
    mm_add_region(&memory->guest, region);
    return 0;
}

int64_t linux_memory_protect(LinuxMemory *memory, uint64_t addr, uint64_t size, uint64_t prot) {
    int error = mm_prepare_protect(&memory->guest, addr, prot, &size);
    if (error || !size) return error;
    if (!inside(memory, addr, size) ||
        guest_memory_prefix(&memory->guest, (GuestAddress){addr}, size, 0) != size) return -ENOMEM;
    error = mm_reserve_regions(&memory->guest, 2);
    if (error) return error;
    error = guest_pager_prepare(&memory->pager, addr, size);
    if (error) return error;
    if (mprotect((void *)addr, size, (int)prot)) return -errno;
    guest_pager_forget(&memory->pager, addr, size);
    mm_protect_range(&memory->guest, addr, size, mm_perms_from_linux_prot(prot));
    return 0;
}

int64_t linux_memory_unmap(LinuxMemory *memory, uint64_t addr, uint64_t size) {
    int error = mm_prepare_unmap(&memory->guest, addr, &size);
    if (error) return error;
    if (!inside(memory, addr, size)) return -EINVAL;
    error = mm_reserve_regions(&memory->guest, 2);
    if (error) return error;
    if (mmap((void *)addr, size, PROT_NONE, MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE,
             -1, 0) == MAP_FAILED) return -errno;
    mm_remove_range(&memory->guest, addr, size);
    guest_pager_forget(&memory->pager, addr, size);
    return 0;
}

uint64_t linux_memory_brk(LinuxMemory *memory, uint64_t addr) {
    if (addr < memory->base + memory->guest.page_size || addr > memory->base + LINUX_GUEST_HEAP_SIZE)
        return memory->brk;
    uint64_t old = align_up(memory, memory->brk), next = align_up(memory, addr);
    if (next < old && linux_memory_unmap(memory, next, old - next)) return memory->brk;
    if (next > old && linux_memory_map(memory, (uint64_t[6]){old, next - old, PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_FIXED_NOREPLACE}, -1, NULL, 0, 0) < 0) return memory->brk;
    return memory->brk = addr;
}

int linux_memory_load(LinuxMemory *memory, const unsigned char *data, ElfImage *elf,
                      GuestAddress *bias) {
    uint64_t low = UINT64_MAX, high = 0;
    for (size_t i = 0; i < elf->region_count; ++i) {
        GuestRegion r = elf->regions[i];
        uint64_t end = r.start.value + r.size;
        if (end > LINUX_GUEST_IMAGE_SIZE || (elf->file_segments[i].offset ^ r.start.value) % memory->guest.page_size)
            return -ENOEXEC;
        if (r.start.value < low) low = r.start.value;
        if (end > high) high = end;
    }
    low = align_down(memory, low);
    high = align_up(memory, high);
    // Keep the span allocated while loading so adjacent holes aren't used as another image's base.
    int64_t start = linux_memory_map(memory, (uint64_t[6]){0, high - low, PROT_NONE, MAP_PRIVATE},
                                     -1, NULL, 0, 0);
    if (start < 0) return (int)start;
    bias->value = (uint64_t)start - low;
    for (size_t i = 0; i < elf->region_count; ++i) {
        GuestRegion r = elf->regions[i];
        struct ElfFileSegment file = elf->file_segments[i];
        uint64_t page = align_down(memory, r.start.value);
        size_t prefix = r.start.value - page;
        uint64_t addr = bias->value + page;
        uint64_t size = align_up(memory, prefix + r.size);
        int error = (int)linux_memory_protect(memory, addr, size, PROT_READ | PROT_WRITE);
        if (error) return error;
        if (file.size) memcpy((void *)(uintptr_t)addr, data + file.offset - prefix, prefix + file.size);
        error = (int)linux_memory_protect(memory, addr, size, mm_linux_prot_from_perms(r.permissions));
        if (error) return error;
    }
    elf->entry.value += bias->value;
    elf->phdr.value += bias->value;
    return 0;
}

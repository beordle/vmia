#include "core/task/darwin_surface.h"
#include "core/mm/mm.h"
#include "core/task/task.h"

#include <stdlib.h>

typedef struct DarwinSurface {
    struct DarwinSurface *next;
    KernelObjectId object;
    uint64_t mapping, length;
    uint32_t connection, id, seed, read_locks, write_locks;
    int releasing;
} DarwinSurface;

enum { SEED_OFFSET = 12, SURFACE_STATE_OFFSET = 128 };

static int64_t unmap_surface_range(KernelTask *task, const GuestHost *host, uint64_t address, uint64_t size) {
    GuestSyscall unmap = {.number = 215, .args = {address, size}};
    return linux_aarch64_syscall(task, host, &unmap).value;
}

uint32_t kernel_darwin_surface_create(KernelTask *task, const GuestHost *host, uint32_t connection,
                                     const DarwinSurfaceLayout *layout, DarwinSurfaceInfo *info) {
    GuestMemory *memory = task->process->memory;
    DarwinAbiState *state = &task->process->darwin;
    if (!memory->objects || state->next_surface == UINT32_MAX) return DARWIN_IO_RETURN_NO_MEMORY;
    DarwinSurface *surface = calloc(1, sizeof(*surface));
    if (!surface) return DARWIN_IO_RETURN_NO_MEMORY;

    uint64_t length = memory->page_size + layout->size;
    GuestSyscall map = {.number = 222, .args = {0, length, 3, 1 | LINUX_MAP_ANONYMOUS, UINT64_MAX, 0}};
    int64_t address = linux_aarch64_syscall(task, host, &map).value;
    if (address < 0) {
        free(surface);
        return DARWIN_IO_RETURN_NO_MEMORY;
    }
    size_t index;
    if (!mm_find_region(memory, (uint64_t)address, &index)) {
        unmap_surface_range(task, host, (uint64_t)address, length);
        free(surface);
        return DARWIN_IO_RETURN_VM_ERROR;
    }
    GuestRegion *region = &memory->regions[index];
    if (!kernel_object_valid(region->object)) {
        // Some mapping adapters leave a plain shared-anonymous mapping unnamed.
        // Assign this new VMA an instance identity before giving it to the client.
        const KernelObjectKey key = {.kind = KERNEL_OBJECT_ANONYMOUS};
        if (region->start.value != (uint64_t)address || region->size != length ||
            kernel_object_get(memory->objects, &key, &region->object)) {
            unmap_surface_range(task, host, (uint64_t)address, length);
            free(surface);
            return DARWIN_IO_RETURN_NO_MEMORY;
        }
        kernel_object_mapping_added(memory, region->object, region->permissions);
    }

    uint32_t id = ++state->next_surface;
    *surface = (DarwinSurface){.next = state->surfaces, .object = memory->regions[index].object,
                               .mapping = (uint64_t)address, .length = length, .connection = connection, .id = id};
    state->surfaces = surface;
    *info = (DarwinSurfaceInfo){
        .pixels = surface->mapping + memory->page_size, .control = surface->mapping,
        .state = surface->mapping + SURFACE_STATE_OFFSET, .id = id,
        .size = layout->size, .width = layout->width, .height = layout->height, .bytes_per_row = layout->bytes_per_row,
        .pixel_format = layout->pixel_format, .mapped_size = layout->size,
        .elements = 0x01010000u | layout->bytes_per_element, .identity = (UINT64_C(1) << 56) | id,
    };
    return 0;
}

// The guest can replace or split its VMAs. Retire only views of this surface, even
// if part of the original address range now belongs to another allocation.
static uint32_t reclaim(KernelTask *task, const GuestHost *host, const DarwinSurface *surface) {
    const GuestMemory *memory = task->process->memory;
    const uint64_t end = surface->mapping + surface->length;
    for (size_t i = 0; i < memory->region_count;) {
        const GuestRegion *region = &memory->regions[i++];
        uint64_t start = region->start.value;
        if (start < surface->mapping || start >= end || region->offset != start - surface->mapping ||
            !kernel_object_same(region->object, surface->object)) continue;
        uint64_t size = region->size < end - start ? region->size : end - start;
        if (unmap_surface_range(task, host, start, size)) return DARWIN_IO_RETURN_VM_ERROR;
        i = 0; // The MM may have compacted or reallocated the region list.
    }
    return 0;
}

uint32_t kernel_darwin_surface_drop(KernelTask *task, const GuestHost *host, uint32_t connection, uint32_t id) {
    DarwinSurface **entry = &task->process->darwin.surfaces;
    while (*entry) {
        DarwinSurface *surface = *entry;
        if (surface->connection != connection || (id && id != surface->id)) {
            entry = &surface->next;
            continue;
        }
        uint32_t status = reclaim(task, host, surface);
        if (status) return status;
        *entry = surface->next;
        free(surface);
        if (id) return 0;
    }
    return id ? DARWIN_IO_RETURN_NOT_FOUND : 0;
}

uint32_t kernel_darwin_surface_trap(KernelTask *task, const GuestHost *host, uint32_t connection,
                                   const uint64_t args[8]) {
    enum { LOCK = 2, UNLOCK = 3, RELEASE = 4, DESTROY_MAPPING = 5, READ_ONLY = 1, AVOID_SYNC = 2 };
    uint32_t selector = (uint32_t)args[1], id = (uint32_t)args[2];
    if (selector < LOCK || selector > DESTROY_MAPPING) return DARWIN_IO_RETURN_UNSUPPORTED;
    DarwinSurface *surface = task->process->darwin.surfaces;
    while (surface && (surface->id != id || surface->connection != connection)) surface = surface->next;
    if (!surface) return DARWIN_IO_RETURN_NOT_FOUND;
    if (selector == DESTROY_MAPPING)
        return surface->releasing ? kernel_darwin_surface_drop(task, host, connection, id) : DARWIN_IO_RETURN_BAD_ARGUMENT;
    if (surface->releasing) return DARWIN_IO_RETURN_NOT_FOUND;
    if (selector == RELEASE) {
        surface->releasing = 1;
        return 0;
    }

    if (args[3] & ~(uint64_t)(READ_ONLY | AVOID_SYNC)) return DARWIN_IO_RETURN_BAD_ARGUMENT;
    int read_only = (args[3] & READ_ONLY) != 0;
    uint32_t *locks = read_only ? &surface->read_locks : &surface->write_locks;
    int locking = selector == LOCK;
    if (locking ? *locks == UINT32_MAX : !*locks) return DARWIN_IO_RETURN_BAD_ARGUMENT;
    const GuestMemory *memory = task->process->memory;
    uint64_t seed_address = surface->mapping + SEED_OFFSET;
    size_t index;
    if (!mm_find_region(memory, seed_address, &index) ||
        !kernel_object_same(memory->regions[index].object, surface->object) ||
        guest_memory_prefix(memory, (GuestAddress){seed_address}, sizeof(surface->seed), GUEST_WRITE) !=
            sizeof(surface->seed)) return DARWIN_IO_RETURN_VM_ERROR;
    uint32_t seed = surface->seed + (locking && !read_only);
    if (guest_copy_out(memory, args[4], &seed, sizeof(seed)) ||
        guest_copy_out(memory, seed_address, &seed, sizeof(seed))) return DARWIN_IO_RETURN_BAD_ARGUMENT;
    if (locking) ++*locks;
    else --*locks;
    surface->seed = seed;
    return 0;
}

void kernel_darwin_surface_forget(DarwinAbiState *state) {
    // Fork and exec rebuild the Mach namespace. The VM owns the corresponding mappings.
    while (state->surfaces) {
        DarwinSurface *surface = state->surfaces;
        state->surfaces = surface->next;
        free(surface);
    }
}
